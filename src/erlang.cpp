// Erlang source forms are terminated by a full stop followed by whitespace.
// Read attributes before binding calls. No preprocessor or project code runs.
#include "facts.hpp"
#include "wire.hpp"
#include <algorithm>
#include <charconv>
#include <unordered_map>
#include <unordered_set>

namespace ct::erl {
using View=std::string_view;
using String=std::string;
using Names=std::unordered_set<String>;
constexpr size_t none=View::npos;
struct Invalid {};
struct Token {
    View text;
    Id line,column;
    size_t close=none;
};

static bool letter(char c) { return (c>='a' && c<='z') || (c>='A' && c<='Z'); }
static bool digit(char c) { return c>='0' && c<='9'; }
static bool ident(char c) { return letter(c) || digit(c) || c=='_' || c=='@'; }

// Retain quoted atom names only in identifier positions. Arbitrary quoted
// values and escaped text cannot become names or dependency keys.
static View atom(View text) {
    if (text.empty() || text.size()>257) return {};
    if (text.front()>='a' && text.front()<='z') return text;
    if (text.front()!='\'' || text.size()<3) return {};
    text=text.substr(1,text.size()-2);
    for (char c:text) if (!ident(c) && c!='.' && c!='-') return {};
    return text;
}

class Lexer {
    View source;
    size_t pos=0;
    Id line=1,column=1;
    std::vector<Token> tokens;
    std::vector<size_t> stack;

    char peek() const { return pos<source.size() ? source[pos] : '\0'; }
    // Input is validated UTF-8. Count physical lines and UTF-16 columns.
    void step() {
        if (pos==source.size()) throw Invalid{};
        unsigned char c=source[pos++];
        if (c=='\n' || c=='\r') {
            if (c=='\r' && peek()=='\n') ++pos;
            ++line;
            column=1;
        } else if ((c&192)!=128) column+=1+(c>=240);
    }

    // Consume one character literal or escape, including punctuation such as $).
    void character() {
        if (peek()=='\\') {
            step();
            if (peek()=='^') step();
        }
        step();
        while ((peek()&192)==128) step();
    }

    // Triple-quoted text may contain ordinary quotes. Consume an entire run
    // of delimiter quotes at once so long quote sequences take linear time.
    void multiline(size_t width) {
        pos+=width;
        column+=Id(width);
        while (peek()) {
            if (peek()!='"') { character(); continue; }
            auto begin=pos;
            while (peek()=='"') step();
            if (pos-begin>=width) return;
        }
        throw Invalid{};
    }

    // Strings are opaque, including embedded comment and form delimiters.
    void quote(char c) {
        if (c=='"') {
            size_t width=0;
            while (pos+width<source.size() && source[pos+width]=='"') ++width;
            if (width>=3 && pos+width<source.size() &&
                (source[pos+width]=='\n' || source[pos+width]=='\r')) {
                multiline(width);
                return;
            }
            if (width>2) {
                pos+=width-width%2;
                column+=Id(width-width%2);
                if (width%2==0) return;
            }
        }
        step();
        while (peek()!=c) character();
        step();
    }

    // Pairing once allows nested argument lists and binary patterns to be
    // skipped in constant time when counting commas in an enclosing call.
    void pair(View token) {
        if (token=="(" || token=="[" || token=="{" || token=="<<")
            stack.push_back(tokens.size()-1);
        if (token!=")" && token!="]" && token!="}" && token!=">>") return;
        if (stack.empty()) throw Invalid{};
        auto& open=tokens[stack.back()];
        stack.pop_back();
        if ((token==")" && open.text!="(") || (token=="]" && open.text!="[") ||
            (token=="}" && open.text!="{") || (token==">>" && open.text!="<<")) throw Invalid{};
        open.close=tokens.size()-1;
    }

    // Distinguish end-of-form dots from record field access and decimal points.
    void token() {
        char c=peek();
        if (static_cast<unsigned char>(c)<=32) { step(); return; }
        if (c=='%') {
            while (peek() && peek()!='\r' && peek()!='\n') step();
            return;
        }
        if (tokens.size()>=2*1024*1024) throw Invalid{};
        auto start=pos;
        Token t{{},line,column};
        if (c=='\'' || c=='"') quote(c);
        else if (c=='$') { step(); character(); }
        else if (ident(c)) { while (ident(peek())) step(); }
        else {
            step();
            if ((c=='-' && peek()=='>') || ((c=='<' || c=='>') && peek()==c)) step();
        }
        t.text=source.substr(start,pos-start);
        if (c=='.' && (static_cast<unsigned char>(peek())<=32 || peek()=='%')) {
            if (!stack.empty()) throw Invalid{};
        } else if (c=='.') t.text="..";
        tokens.push_back(t);
        pair(t.text);
    }
public:
    // All token views expire before scan_erlang returns.
    std::vector<Token> run(View text) {
        source=text;
        while (pos<source.size()) token();
        if (!stack.empty() || (!tokens.empty() && tokens.back().text!=".")) throw Invalid{};
        return std::move(tokens);
    }
};

struct Function {
    size_t start,end;
    Id arity;
    String label;
};

// A key includes arity, so adding a distinct overload need not invalidate
// existing callers. Private functions are always scoped to their source path.
class Scanner {
    const File& file;
    std::vector<Token> tokens;
    std::vector<Function> functions;
    View module;
    bool export_all=false;
    Names exports,locals,provided,needed;
    std::unordered_map<String,View> imports;
    Facts facts;
    Writer declarations,references;
    size_t budget=32*1024*1024;

    View at(size_t i) const { return i<tokens.size() ? tokens[i].text : View{}; }
    // Limit repeated qualified names even when a file has many identical calls.
    void charge(size_t bytes) {
        if (bytes>budget) throw Invalid{};
        budget-=bytes;
    }

    // Only normalized integer arities from an explicit name/arity pair are safe.
    void entry(View name,View count,View from) {
        Id n=0;
        auto finish=count.data()+count.size();
        auto parsed=std::from_chars(count.data(),finish,n);
        if (parsed.ec!=std::errc{} || parsed.ptr!=finish || n>255) return;
        auto label=String(name)+"/"+std::to_string(n);
        if (from.empty()) {
            exports.insert(label);
            return;
        }
        auto [it,added]=imports.emplace(label,from);
        if (!added && it->second!=from) it->second={};
    }

    // Match literal name/arity entries. Ignore macros and nested attribute terms.
    void entries(size_t list,View from) {
        if (at(list)!="[") return;
        auto end=tokens[list].close;
        for (size_t i=list+1;i<end;) {
            size_t limit=i;
            while (limit<end && at(limit)!=",") {
                auto close=tokens[limit].close;
                limit=close==none ? limit+1 : close+1;
            }
            View name=atom(at(i));
            if (limit==i+3 && !name.empty() && at(i+1)=="/") entry(name,at(i+2),from);
            i=limit+1;
        }
    }

    // Attributes can precede or follow a definition. Specs, records, includes
    // and macro definitions must not introduce executable call sites.
    void attribute(size_t i,size_t end) {
        if (at(i+2)!="(" || tokens[i+2].close!=end-1) return;
        View kind=at(i+1);
        if (kind=="module") {
            if (!module.empty()) throw Invalid{};
            module=atom(at(i+3));
        } else if (kind=="export") entries(i+3,{});
        else if (kind=="import" && at(i+4)=="," && !atom(at(i+3)).empty())
            entries(i+5,atom(at(i+3)));
        else if (kind=="compile") {
            size_t begin=i+3,limit=end-1;
            if (at(begin)=="[") { limit=tokens[begin].close; ++begin; }
            for (size_t j=begin;j<limit;++j) {
                if (at(j)=="export_all") export_all=true;
                if (tokens[j].close!=none) j=tokens[j].close;
            }
        }
    }

    // A case or anonymous fun can contain commas outside ordinary brackets.
    // Match keyword blocks only in executable forms, never inside type specs.
    void blocks(size_t begin,size_t end) {
        std::vector<size_t> pending;
        for (size_t i=begin;i<end;++i) {
            auto word=at(i);
            bool lambda=word=="fun" && (at(i+1)=="(" || at(i+2)=="(");
            if (lambda || word=="begin" || word=="case" || word=="if" || word=="receive" || word=="try")
                pending.push_back(i);
            if (word=="end" && !pending.empty()) {
                tokens[pending.back()].close=i;
                pending.pop_back();
            }
        }
    }

    // Count top-level arguments only, including tuples, lists, maps and binaries.
    Id arity(size_t open) const {
        auto end=tokens[open].close;
        if (end==none || end==open+1) return 0;
        Id count=1;
        for (size_t i=open+1;i<end;++i) {
            if (tokens[i].close!=none && tokens[i].close<end) i=tokens[i].close;
            else if (at(i)==",") ++count;
        }
        return count;
    }

    // One full stop closes all clauses of a single function. Further clauses
    // share this node and their heads are excluded from the call scan.
    void form(size_t begin,size_t end) {
        if (at(begin)=="-") { attribute(begin,end); return; }
        auto name=atom(at(begin));
        if (name.empty() || at(begin+1)!="(") return;
        auto after=tokens[begin+1].close+1;
        if (at(after)!="->" && at(after)!="when") return;
        blocks(begin,end);
        auto count=arity(begin+1);
        auto label=String(name)+"/"+std::to_string(count);
        locals.insert(label);
        functions.push_back({begin,end,count,std::move(label)});
    }

    // Advertise only explicit exports for remote and imported lookups.
    void advertise(Id id,const String& key,Id count) {
        charge(key.size()+16);
        provided.insert(key);
        declarations.number(id);
        declarations.text(key);
        declarations.number(count);
        declarations.number(count);
    }

    // Dynamic receivers, unknown macros and conflicting imports carry no key.
    String lookup(size_t i,const String& label) const {
        View remote;
        if (at(i-1)==":") {
            if (at(i-3)=="?") {
                if (at(i-2)=="MODULE") remote=module;
            } else remote=atom(at(i-2));
        } else {
            auto it=imports.find(label);
            if (it==imports.end()) return "erlang:local:"+file.path+":"+label;
            if (!locals.contains(label)) remote=it->second;
        }
        if (remote.empty()) return {};
        return "erlang:export:"+String(remote)+":"+label;
    }

    // Preserve every physical call. A variable function or module remains
    // unresolved even when a project declaration has the same spelling.
    void calls(const Function& fn,Id id) {
        static const std::unordered_set<View> keywords{
            "fun","when","if","case","of","begin","end","receive","try","catch","after","not",
            "and","or","xor","andalso","orelse","bnot","band","bor","bxor","div","rem","bsl","bsr"};
        for (size_t i=tokens[fn.start+1].close+1;i<fn.end;++i) {
            if (at(i+1)!="(" || at(i-1)=="?" || keywords.contains(at(i))) continue;
            auto name=atom(at(i));
            bool variable=at(i).front()=='_' || (at(i).front()>='A' && at(i).front()<='Z');
            if (name.empty() && !variable) continue;
            auto after=tokens[i+1].close+1;
            if (at(i-1)==";" && name==atom(at(fn.start)) && (at(after)=="when" || at(after)=="->")) {
                i=after-1;
                continue;
            }
            auto count=arity(i+1);
            String key;
            if (variable) name=at(i);
            else key=lookup(i,String(name)+"/"+std::to_string(count));
            charge(key.size()+name.size()+24);
            if (!key.empty()) needed.insert(key);
            references.number(id);
            references.number(tokens[i].line);
            references.number(tokens[i].column);
            references.text(name);
            references.text(key);
            references.number(count);
        }
    }

    // Publish the first clause's physical position as the stable location.
    void emit(const Function& fn) {
        auto& t=tokens[fn.start];
        Id id=Id(facts.nodes.size());
        charge(file.path.size()+module.size()+fn.label.size()*2+64);
        facts.nodes.push_back({file.path,t.line,t.column,String(atom(t.text)),"function",
                               String(module)+":"+fn.label,"native-erlang"});
        advertise(id,"erlang:local:"+file.path+":"+fn.label,fn.arity);
        if (export_all || exports.contains(fn.label))
            advertise(id,"erlang:export:"+String(module)+":"+fn.label,fn.arity);
        calls(fn,id);
    }
public:
    explicit Scanner(const File& input):file(input),tokens(Lexer().run(file.text)) {}

    // Stable ordering makes incremental metadata independent of hash iteration.
    Facts run() {
        size_t begin=0;
        for (size_t i=0;i<tokens.size();++i) {
            if (at(i)!=".") continue;
            form(begin,i);
            begin=i+1;
        }
        if (module.empty()) throw Invalid{};
        for (auto& fn:functions) emit(fn);
        facts.declarations=std::move(declarations.data);
        facts.references=std::move(references.data);
        facts.provides.assign(provided.begin(),provided.end());
        facts.requires_keys.assign(needed.begin(),needed.end());
        std::sort(facts.provides.begin(),facts.provides.end());
        std::sort(facts.requires_keys.begin(),facts.requires_keys.end());
        return std::move(facts);
    }
};
}

// Never publish a partial collection after a malformed form or resource limit.
ct::Facts ct::scan_erlang(const File& file) {
    try { return erl::Scanner(file).run(); }
    catch (const erl::Invalid&) {
        Facts rejected;
        rejected.errors=1;
        return rejected;
    }
}
