#include "hdl.hpp"

namespace ct::hdl {
namespace {
// HDL basic identifiers use ASCII letters. Do not depend on process locale.
char lower(char c) { return c>='A' && c<='Z'?char(c+'a'-'A'):c; }
bool letter(char c) { return (c>='a' && c<='z') || (c>='A' && c<='Z') || c=='_'; }
bool digit(char c) { return c>='0' && c<='9'; }

// Consume comments, strings, extended identifiers and compiler directives
// without storing their contents or interpreting names in their bodies.
class Cursor {
    View source;
    size_t pos=0;
    Pos point{1,1};
public:
    explicit Cursor(View input):source(input) {}
    size_t index() const { return pos; }
    Pos at() const { return point; }
    char ch(size_t ahead=0) const { return pos+ahead<source.size()?source[pos+ahead]:0; }
    // CRLF is one line break. Supplementary code points use two UTF-16 units.
    void step() {
        unsigned char c=source[pos++];
        if (c=='\r' || c=='\n') {
            if (c=='\r' && ch()=='\n') ++pos;
            ++point.line;
            point.column=1;
        } else if ((c&192)!=128) point.column+=1+(c>=240);
    }
    // Extended names are opaque, preventing their punctuation from opening groups.
    void extended(bool vhdl) {
        step();
        if (!vhdl) {
            while (ch() && !space(ch())) step();
            return;
        }
        while (ch() && ch()!='\\') step();
        if (!ch()) throw Invalid{};
        step();
    }
    // Backslash-continued macro bodies are opaque, including nested delimiters.
    void line(bool macro) {
        while (ch()) {
            if (ch()=='\n' || ch()=='\r') {
                bool more=macro && pos && source[pos-1]=='\\';
                step();
                if (!more) break;
            } else step();
        }
    }
    // A block comment may span declaration boundaries.
    void block() {
        step();
        step();
        while (ch() && !(ch()=='*' && ch(1)=='/')) step();
        if (!ch()) throw Invalid{};
        step();
        step();
    }
    // VHDL doubles quotes, while Verilog uses backslash escapes.
    void quoted(bool vhdl) {
        step();
        while (ch()) {
            char c=ch();
            step();
            if (c=='"') {
                if (!vhdl || ch()!='"') return;
                step();
            } else if (!vhdl && c=='\\' && ch()) step();
        }
        throw Invalid{};
    }
};

// Suppress preprocessor directive lines. Neither branch selection nor macro
// expansion can be inferred without the user's compilation environment.
bool directive(View name) {
    for (View key:{"define","include","ifdef","ifndef","else","elsif","endif","timescale",
                   "default_nettype","undef","pragma","line","resetall","begin_keywords","end_keywords"})
        if (name==key) return true;
    return false;
}
}

// Preserve UTF-16 positions and avoid recursion even on deeply nested HDL.
// Numeric syntax (including 8'hFF) never becomes an identifier.
Tokens::Tokens(View source,bool vhdl):original(source) {
    if (vhdl) {
        folded=source;
        for (char& c:folded) c=lower(c);
        source=folded;
    }
    Cursor cur(source);
    std::vector<Id> groups;
    while (cur.ch()) {
        char c=cur.ch();
        if (space(c) || c=='\f') { cur.step(); continue; }
        if (c=='/' && cur.ch(1)=='*') { cur.block(); continue; }
        if (c==(vhdl?'-':'/') && cur.ch(1)==c) { cur.line(false); continue; }
        auto pos=cur.at();
        size_t start=cur.index();
        bool name=letter(c);
        if (c=='"') cur.quoted(vhdl);
        else if (c=='\\') cur.extended(vhdl);
        else if (vhdl && c=='\'' && cur.ch(2)=='\'') {
            cur.step();
            cur.step();
            cur.step();
        } else if (!vhdl && c=='`') {
            cur.step();
            while (letter(cur.ch()) || digit(cur.ch())) cur.step();
            if (directive(source.substr(start+1,cur.index()-start-1))) {
                cur.line(true);
                continue;
            }
        } else if (name || digit(c) || (!vhdl && (c=='\'' || c=='$'))) {
            cur.step();
            while (letter(cur.ch()) || digit(cur.ch()) ||
                   (!vhdl && (cur.ch()=='$' || (!name && cur.ch()=='\'')))) cur.step();
            if (name && cur.index()-start>256) throw Invalid{};
        } else {
            cur.step();
            if ((c=='=' && cur.ch()=='>') || (c=='<' && cur.ch()=='=')) cur.step();
        }
        if (items.size()>=1024*1024) throw Invalid{};
        Id i=Id(items.size());
        items.push_back({source.substr(start,cur.index()-start),pos,i+1,name});
        if (c=='(' || c=='[' || c=='{') groups.push_back(i);
        if (c==')' || c==']' || c=='}') {
            if (groups.empty()) throw Invalid{};
            auto& open=items[groups.back()];
            char expected='(';
            if (c==']') expected='[';
            if (c=='}') expected='{';
            if (open.text.front()!=expected) throw Invalid{};
            open.next=i+1;
            groups.pop_back();
        }
    }
    if (!groups.empty()) throw Invalid{};
}

// Convert the folded byte offset back to a slice of the original input.
View Tokens::spelling(size_t i) const {
    auto text=items.at(i).text;
    if (folded.empty()) return text;
    return original.substr(size_t(text.data()-folded.data()),text.size());
}

// Architecture scope includes its entity since an architecture name is local.
Unit::Unit(const Tokens& t,Output& out,size_t name,View kind,String scope):
    t(t),out(out),scope(std::move(scope)),owner(out.node(t.at(name),t.spelling(name),kind,this->scope)) {
    if (kind!="hdl-architecture") out.define(owner,"instantiates:hdl:"+this->scope);
    if (kind=="hdl-entity") out.define(owner,"implements:hdl:"+this->scope);
}

// Qualifying a member prevents renumbering equal names in unrelated modules.
Id Unit::member(size_t name,View kind) {
    Id id=out.node(t.at(name),t.spelling(name),kind,scope+"."+String(t[name]));
    out.child(owner,id,t.at(name),t.spelling(name));
    if (kind=="hdl-port" || kind=="hdl-signal") {
        auto [entry,unique]=nets.try_emplace(t[name],Net{id});
        if (!unique) entry->second.id=missing;
    }
    return id;
}

// Name-based port connections work across files in either source order.
void Unit::port(size_t name) {
    Id id=member(name,"hdl-port");
    auto key=scope+"."+String(t[name]);
    out.define(id,"uses:hdl:"+key);
    // A VHDL architecture may read a port defined in a separate file.
    if (scope.starts_with("vhdl:")) {
        out.define(id,"reads:hdl:"+key);
        out.define(id,"writes:hdl:"+key);
    }
}

// Local declarations shadow ports. Publish local keys only when accessed.
// Resolve external VHDL ports through the entity, never by bare signal name.
void Unit::reference(size_t name,bool write) {
    String prefix=write?"writes:hdl:":"reads:hdl:";
    auto found=nets.find(t[name]);
    String key;
    if (found!=nets.end()) {
        auto& net=found->second;
        if (net.id==missing) return;
        key=prefix+scope+"."+String(t[name]);
        bool& defined=write?net.written:net.read;
        if (!defined) out.define(net.id,key);
        defined=true;
    } else {
        if (entity_scope.empty()) return;
        key=prefix+entity_scope+"."+String(t[name]);
    }
    out.use(owner,t.at(name),t.spelling(name),key);
}

// Accept direct scalar transfers only, not comparisons or inferred flow
// through an expression. Keep the two physical sites independently searchable.
void Unit::assignment(size_t lhs) {
    if (!t.name(lhs) || !t.name(lhs+2) || t[lhs+3]!=";") return;
    if (t[lhs+1]!="<=" && (t[lhs+1]!="=" || t[lhs-1]!="assign")) return;
    reference(lhs,true);
    reference(lhs+2,false);
}

// Only named associations have an explicit formal port. Parameter overrides
// and positional actuals cannot establish a formal name by themselves.
void Unit::instance(size_t label,size_t target,size_t open,View family) {
    Id id=member(label,"hdl-instance");
    String key=String(family)+":"+String(t[target]);
    if (family=="vhdl" && target>=2 && t[target-1]=="." && t[target-2]!="work") {
        // An external library is a real instance, but inferring a local
        // definition by simple name could wire the wrong implementation.
        auto qualified=String(t.spelling(target-2))+"."+String(t.spelling(target));
        out.use(id,t.at(target-2),qualified,"instantiates:hdl:external:"+qualified);
        return;
    }
    out.use(id,t.at(target),t.spelling(target),"instantiates:hdl:"+key);
    if (t[open]!="(") return;
    size_t end=t.next(open)-1;
    for (size_t i=open+1;i<end;i=t.next(i)) {
        if (i>open+1 && t[i-1]!=",") continue;
        size_t formal=i;
        if (family=="verilog") {
            if (t[i]!=".") continue;
            ++formal;
        } else if (t[formal+1]!="=>") continue;
        if (t.name(formal))
            out.use(id,t.at(formal),t.spelling(formal),"uses:hdl:"+key+"."+String(t[formal]));
    }
}

namespace {
// Handle ANSI headers, non-ANSI name lists and internal net declarations.
// Skip packed and unpacked dimensions and keep the name before any default.
void members(const Tokens& t,Unit& unit,size_t start,size_t end,bool ports) {
    size_t name=end;
    bool value=false;
    for (size_t i=start;i<=end;i=t.next(i)) {
        if (i==end || t[i]==",") {
            if (name!=end) {
                if (ports) unit.port(name);
                else unit.member(name,"hdl-signal");
            }
            if (i==end) break;
            name=end;
            value=false;
        } else if (t[i]=="=" || t[i]==".") value=true;
        else if (!value && t.name(i)) name=i;
    }
}

// Recognize module #(...) instance (...), next (...). Reject functions and
// control constructs by requiring a full statement and excluding keywords.
size_t instances(const Tokens& t,Unit& unit,size_t target) {
    if (!t.name(target)) return target;
    for (View word:{"function","task","return","if","else","while","always","initial",
                    "always_comb","always_ff","always_latch","assert","assume","cover","final",
                    "input","output","inout","assign","typedef","property","sequence",
                    "restrict","begin","end","fork","join","generate","endgenerate","repeat"})
        if (t[target]==word) return target;
    size_t label=target+1;
    if (t[label]=="#" && t[label+1]=="(") label=t.next(label+1);
    while (t.name(label)) {
        size_t open=label+1;
        while (t[open]=="[") open=t.next(open);
        if (t[open]!="(") return target;
        auto end=t.next(open);
        if (t[end]!="," && t[end]!=";") return target;
        unit.instance(label,target,open,"verilog");
        if (t[end]==";") return end;
        label=end+1;
    }
    return target;
}

// Instance declarations start at a statement boundary, e.g. after an
// endgenerate, the condition of a generate-if or a named begin block.
bool boundary(const Tokens& t,size_t i) {
    for (View word:{";","begin",")","generate","end","endgenerate","endfunction","endtask","endcase"})
        if (t[i-1]==word) return true;
    return i>=2 && t[i-2]==":";
}

// Non-ANSI ports were already declared by the name list in the header.
// Skip their type statements so an output reg is not a second signal.
size_t body(const Tokens& t,Unit& unit,size_t start,View stop) {
    for (size_t i=start;i<t.size();++i) {
        auto word=t[i];
        if (word==stop) return i;
        bool port=word=="input" || word=="output" || word=="inout";
        if (port || word=="wire" || word=="logic" || word=="reg" || word=="bit" || word=="tri") {
            auto first=i+1;
            while (i<t.size() && t[i]!=";" && t[i]!=stop) i=t.next(i);
            if (t[i]!=";") throw Invalid{};
            if (!port) members(t,unit,first,i,false);
            continue;
        }
        if (!t.name(i)) continue;
        if (t[i-1]=="assign" || t[i-1]==";" || t[i-1]==")" || t[i-1]=="begin" || t[i-1]=="else")
            unit.assignment(i);
        if (boundary(t,i)) i=instances(t,unit,i);
    }
    throw Invalid{};
}

// Scan design units, including parameterized interfaces. Do not treat V
// language's "module main" line as a Verilog declaration without its header.
void verilog(const Tokens& t,Output& out) {
    for (size_t i=0;i<t.size();++i) {
        bool iface=t[i]=="interface";
        if (!iface && t[i]!="module" && t[i]!="macromodule") continue;
        if (i && (t[i-1]=="extern" || t[i-1]=="virtual")) continue;
        size_t name=i+1;
        if (t[name]=="automatic" || t[name]=="static") ++name;
        if (!t.name(name)) continue;
        size_t cursor=name+1;
        // A SystemVerilog header may import packages before the parameter list.
        while (t[cursor]=="import") {
            while (cursor<t.size() && t[cursor]!=";") cursor=t.next(cursor);
            if (cursor==t.size()) throw Invalid{};
            ++cursor;
        }
        if (t[cursor]=="#" && t[cursor+1]=="(") cursor=t.next(cursor+1);
        size_t ports=cursor;
        if (t[ports]=="(") cursor=t.next(ports);
        if (t[cursor]!=";") continue;
        Unit unit(t,out,name,iface?"hdl-interface":"hdl-module","verilog:"+String(t[name]));
        if (ports<cursor) members(t,unit,ports+1,cursor-1,true);
        View stop=iface?"endinterface":"endmodule";
        i=body(t,unit,cursor+1,stop);
    }
}
}
}

namespace ct {
// Case-insensitive suffixes, without changing case-sensitive Verilog names.
std::string hdl_provider(std::string_view path) {
    auto dot=path.rfind('.');
    if (dot==path.npos || path.size()-dot>5) return {};
    std::string ext(path.substr(dot));
    for (auto& c:ext) c=hdl::lower(c);
    if (ext==".v" || ext==".vh") return "native-verilog";
    if (ext==".sv" || ext==".svh") return "native-systemverilog";
    if (ext==".vhd" || ext==".vhdl") return "native-vhdl";
    return {};
}

// Publish all or nothing on lexical errors or bounded scanner overflow.
Facts scan_hdl(const File& file) {
    try {
        auto provider=hdl_provider(file.path);
        bool vhdl=provider=="native-vhdl";
        hdl::Tokens tokens(file.text,vhdl);
        symbols::Output out(file,provider);
        if (vhdl) hdl::vhdl(tokens,out);
        else hdl::verilog(tokens,out);
        return out.finish();
    } catch (const symbols::Invalid&) {
        Facts result;
        result.errors=1;
        return result;
    }
}
}
