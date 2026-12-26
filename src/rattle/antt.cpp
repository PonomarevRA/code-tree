#include "rattle/antt_module.hpp"

#include <algorithm>
#include <unordered_set>

namespace ct::documents {
namespace {

// AnTT names are maximal runs. In particular a--b and a=b are names,
// whereas a standalone -- starts a comment and a standalone = a clause.
struct Token {
    View text;
    Pos pos;
};
using Row=std::vector<Token>;

// Return the byte width of punctuation that splits adjacent names.
size_t delimiter(View s) {
    if (View("(){};,@\"").find(s.front())!=View::npos) return 1;
    if (s.starts_with("⦃") || s.starts_with("⦄")) return 3;
    return 0;
}

// Skip nested comments and quoted text before applying the layout rules.
// Retain dotted paths as a unit so projections never bind as free names.
void tokenize(View line,Lines& lines,size_t& depth,Row& row) {
    row.clear();
    while (!line.empty()) {
        if (line.starts_with("{-")) { ++depth; line.remove_prefix(2); continue; }
        if (depth) {
            if (line.starts_with("-}")) { --depth; line.remove_prefix(2); }
            else line.remove_prefix(1);
            continue;
        }
        if (space(line.front())) { line.remove_prefix(1); continue; }
        if (line.starts_with("--")) break;
        if (line.front()=='"' || line.starts_with("b'")) {
            char end=line.front()=='"'?'"':'\'';
            line.remove_prefix(end=='"'?1:2);
            while (!line.empty()) {
                char c=line.front();
                line.remove_prefix(1);
                if (c==end) break;
                if (c=='\\' && !line.empty()) line.remove_prefix(1);
            }
            continue;
        }
        auto n=delimiter(line);
        if (!n) {
            while (n<line.size() && !space(line[n]) && !delimiter(line.substr(n))) {
                if (line[n]=='.' && line.substr(n+1).starts_with("--")) { ++n; break; }
                ++n;
            }
        }
        if (n>1024 || row.size()>=16384) throw Invalid{};
        auto name=line.substr(0,n);
        row.push_back({name,lines.location(name)});
        line.remove_prefix(n);
    }
}

// Module paths default to the last component as a local alias.
View leaf(View path) { return path.substr(path.rfind('.')+1); }

using antt_detail::Module;

struct Import {
    Id node;
    String path;
};

struct Scope {
    Id column,owner;
    String prefix;
    View member,data_type;
    bool visible;
    std::unordered_map<View,Import> imports;
    std::unordered_map<View,String> children;
};

// Track the indentation of actual declaration blocks. An indented term
// containing a let signature, record literal or tactic is not a new block.
class Scanner {
    Output& out;
    Module module;
    std::vector<Scope> scopes;
    std::unordered_map<String,Id> locals;
    std::unordered_set<View> bound;
    String lookup;
    std::vector<std::pair<Id,Pos>> top;
    Id current=missing;
    bool enter=false;
    String import_path;
    Id import_id=missing;
    bool public_import=false,items=false;
    size_t import_budget=4u<<20;

    // Defer the file anchor until real declaration coordinates are reserved.
    Id add(Token token,View kind) {
        Id id=out.node(token.pos,token.text,kind);
        Id parent=scopes.back().owner;
        if (parent==missing) top.emplace_back(id,token.pos);
        else out.local_link(parent,id,token.pos,"contains");
        return id;
    }

    // Public bindings use the same crate-qualified key as .rt contracts.
    String symbol(View name) const {
        return "uses:antt:"+module.root+":"+module.name+"."+scopes.back().prefix+String(name);
    }

    // Mark conflicting aliases as ambiguous rather than choosing a winner.
    void alias(View name,Id id,String path) {
        auto bytes=path.size()+name.size()+80;
        if (bytes>import_budget) throw Invalid{};
        import_budget-=bytes;
        auto [it,ok]=scopes.back().imports.try_emplace(name,Import{id,std::move(path)});
        if (!ok) it->second={missing,{}};
    }

    // A library can hide a whole subtree with a private file module.
    // Record each applicable boundary even in the absence of a declaration,
    // so adding or removing a private mod also invalidates unchanged callers.
    void use(Id id,Pos pos,View name,View relation,const String& path) {
        String key=String(relation)+":antt:"+module.root+":"+path;
        if (!module.library || !path.starts_with("src.")) {
            out.use(id,pos,name,key);
            return;
        }
        Writer guarded;
        guarded.data="antt:guard:";
        guarded.text(key);
        out.dependency(key);
        size_t start=4;
        for (size_t depth=0;start<path.size();++depth) {
            if (depth>=64) throw Invalid{};
            auto end=path.find('.',start);
            View parent=View(path).substr(0,start-1);
            if (module.name!=parent && !View(module.name).starts_with(String(parent)+".")) {
                String boundary="antt:private:"+module.root+":"+path.substr(0,end);
                out.dependency(boundary);
                guarded.text(boundary);
            }
            if (end==View::npos) break;
            start=end+1;
        }
        out.reference(id,pos,name,guarded.data);
    }

    // Item lists may span lines. The module parameters before use do not
    // introduce aliases; an explicit as changes only the visible name.
    void import_items(const Row& row,size_t at) {
        while (at<row.size()) {
            Token tok=row[at++];
            if (!items) { items=tok.text=="use"; continue; }
            if (tok.text=="," || tok.text=="syntax" || tok.text=="*") continue;
            View name=leaf(tok.text);
            if (at+1<row.size() && row[at].text=="as") {
                tok.pos=row[at+1].pos;
                name=row[at+1].text;
                at+=2;
            }
            if (name.empty()) continue;
            Id source=import_id;
            if (public_import) {
                source=out.node(tok.pos,name,"antt-reexport");
                out.local_link(import_id,source,tok.pos,"contains");
                out.define(source,symbol(name));
            }
            String path;
            if (!import_path.empty()) {
                path=import_path+"."+String(tok.text);
                use(source,tok.pos,tok.text,"uses",path);
            }
            alias(name,source,std::move(path));
        }
    }

    // Keep external imports as local evidence even when the corresponding
    // source is unavailable in the current package.
    void import(const Row& row,size_t at,bool visible) {
        bool from=row[at++].text=="from";
        if (at==row.size()) return;
        auto tok=row[at++];
        Id id=add(tok,"antt-import");
        import_path=module.imported(tok.text);
        // A declared child belongs to this module, including nested files
        // whose basename is also present under another package root.
        auto head=tok.text.substr(0,tok.text.find('.'));
        for (auto scope=scopes.rbegin();scope!=scopes.rend();++scope) {
            auto child=scope->children.find(head);
            if (child==scope->children.end()) continue;
            import_path=child->second+String(tok.text.substr(head.size()));
            break;
        }
        if (!import_path.empty())
            use(id,tok.pos,tok.text,"includes",import_path);
        if (from) {
            import_id=id;
            items=false;
            public_import=visible;
            import_items(row,at);
        } else {
            View name=leaf(tok.text);
            if (row.size()>=at+2 && row[row.size()-2].text=="as") name=row.back().text;
            alias(name,id,import_path);
            if (visible) out.define(id,symbol(name));
        }
    }

    // Resolve through the innermost visible block first. Member projections
    // without an explicit module alias are not guessed from a global suffix.
    void reference(Token token) {
        auto text=token.text;
        auto head=text.substr(0,text.find('.'));
        if (head.empty() || bound.contains(head)) return;
        for (auto s=scopes.rbegin();s!=scopes.rend();++s) {
            lookup.assign(s->prefix).append(text);
            auto hit=locals.find(lookup);
            if (hit!=locals.end()) {
                if (hit->second!=missing && hit->second!=current)
                    out.local_link(current,hit->second,token.pos,"uses");
                return;
            }
            auto found=s->imports.find(head);
            if (found==s->imports.end()) continue;
            auto& target=found->second;
            if (target.node==missing) return;
            if (target.path.empty()) out.local_link(current,target.node,token.pos,"uses");
            else use(current,token.pos,text,"uses",target.path+String(text.substr(head.size())));
            return;
        }
    }

    // Limit memory even for malformed files containing only local bindings.
    void bind(View name) {
        if (bound.size()>=65536) throw Invalid{};
        bound.insert(name);
    }

    // Skip the left-hand side of equations and common binders. The set is
    // conservative for the remaining lines of the same signature and body.
    void terms(const Row& row,size_t at) {
        if (current==missing) return;
        for (;at<row.size();++at) {
            auto tok=row[at];
            if (tok.text=="λ" || tok.text=="let" || tok.text=="have") {
                if (at+1<row.size()) {
                    auto name=row[at+1].text;
                    if (name.ends_with('.')) name.remove_suffix(1);
                    bind(name);
                }
                continue;
            }
            if (at+1<row.size() && (row[at+1].text==":" || row[at+1].text=="=")) {
                if (row[at+1].text==":") bind(tok.text);
                continue;
            }
            reference(tok);
        }
    }

    // A following indented declaration starts the new section. A flush
    // left continuation after 'mod X ... where' belongs to the file.
    void block(Id owner,String prefix,View member,bool visible,View data_type={}) {
        if (prefix.size()>1024 || scopes.size()>=64) throw Invalid{};
        scopes.push_back({0,owner,std::move(prefix),member,data_type,visible,{},{}});
        enter=true;
    }

    // Dispatch an aligned line after consuming the optional declaration marks.
    void declaration(const Row& row) {
        auto& scope=scopes.back();
        size_t at=0;
        bool pub=false,axiom=false;
        while (at+1<row.size() && row[at+1].text!=":") {
            View mark=row[at].text;
            if (mark=="pub") pub=true;
            else if (mark=="axiom") axiom=true;
            else if (mark!="abbrev" && mark!="unfoldable" && mark!="instance" && mark!="pattern") break;
            ++at;
        }
        bool visible=pub && scope.visible;
        View head=row[at].text;
        // 'from' is also a legal field or function name.
        bool has_path=at+1<row.size() && row[at+1].text!=":" && row[at+1].text!="=";
        if (has_path && (head=="from" || head=="use")) {
            current=missing;
            import(row,at,visible);
            return;
        }
        if (head=="ruleset" && at+2<row.size() && row[at+2].text=="=") {
            bound.clear();
            define(row[at+1],"antt-ruleset",visible);
            terms(row,at+3);
            return;
        }
        if (head=="mutual") {
            block(scope.owner,scope.prefix,{},scope.visible);
            return;
        }
        if ((head=="mod" || head=="module") && at+1<row.size()) {
            auto tok=row[at+1];
            if (tok.text=="_") block(scope.owner,scope.prefix,{},scope.visible);
            else {
                current=add(tok,"antt-module");
                if (row.back().text=="where")
                    block(current,scope.prefix+String(tok.text)+".",{},visible);
                else if (at+2==row.size()) {
                    auto path=module.name+"."+String(tok.text);
                    if (module.library && !visible)
                        out.define(current,"antt:private:"+module.root+":"+path);
                    scope.children.emplace(tok.text,path);
                    out.use(current,tok.pos,tok.text,"includes:antt:"+module.root+":"+path);
                }
            }
            return;
        }
        signature(row,at,visible,axiom);
    }

    // Clauses share their signature's node. Only text after the equals sign
    // is a term, and names to its left may shadow imported definitions.
    void clause(const Row& row,size_t at) {
        if (row[at].text=="unfolding") { terms(row,at+1); return; }
        size_t eq=at;
        while (eq<row.size() && row[eq].text!="=") ++eq;
        if (eq==row.size()) return;
        for (size_t i=at+1;i<eq;++i) bind(row[i].text);
        terms(row,eq+1);
    }

    // A public data type exposes both C and Type.C. Two data types can
    // share C without making a qualified constructor reference ambiguous.
    void define(Token tok,View kind,bool visible) {
        const auto& scope=scopes.back();
        current=add(tok,kind);
        auto publish=[&](const String& name) {
            auto [it,unique]=locals.emplace(scope.prefix+name,current);
            if (!unique) it->second=missing;
            if (visible) out.define(current,symbol(name));
        };
        publish(String(tok.text));
        if (!scope.data_type.empty()) publish(String(scope.data_type)+"."+String(tok.text));
    }

    // A signature can have level parameters before its colon. Constructors
    // and record fields on one line each get their own coordinates.
    void signature(const Row& row,size_t at,bool visible,bool axiom) {
        auto& scope=scopes.back();
        auto head=row[at].text;
        bool type=(head=="data" || head=="record") && at+1<row.size() && row[at+1].text!="{";
        if (type) ++at;
        size_t colon=at+1;
        if (colon<row.size() && row[colon].text=="{") {
            while (colon<row.size() && row[colon].text!="}") ++colon;
            ++colon;
        } else if (!scope.member.empty()) {
            while (colon<row.size() && row[colon].text!=":" && row[colon].text!="=") ++colon;
        }
        if (!type && (colon>=row.size() || row[colon].text!=":")) {
            clause(row,at);
            return;
        }
        bound.clear();
        View kind=scope.member;
        if (type) kind=head=="data"?"antt-data":"antt-record";
        else if (axiom) kind="antt-axiom";
        else if (kind.empty()) {
            bool proof=module.name=="proofs" || module.name.starts_with("proofs.") ||
                       module.name=="invariants" || module.name.starts_with("invariants.");
            kind=proof?"antt-proof":"antt-definition";
        }
        size_t end=type || scope.member.empty()?at+1:colon;
        if (!scope.data_type.empty()) visible=scope.visible;
        for (size_t i=at;i<end;++i) define(row[i],kind,visible);
        terms(row,type?at+1:colon+1);
        if (type) {
            String prefix=scope.prefix;
            if (head=="record") prefix+=String(row[at].text)+".";
            if (head=="record") block(current,std::move(prefix),"antt-field",visible);
            else block(current,std::move(prefix),"antt-constructor",visible,row[at].text);
        }
    }

public:
    Scanner(Output& output,View path):out(output),module(path) {}

    // Align declarations on their first token, including modifiers.
    void consume(const Row& row) {
        Id col=row.front().pos.column;
        if (scopes.empty()) scopes.push_back({col,missing,{},{},{},true,{},{}});
        if (enter) {
            if (col>scopes[scopes.size()-2].column) scopes.back().column=col;
            else scopes.pop_back();
            enter=false;
            current=missing;
        }
        while (scopes.size()>1 && col<scopes.back().column) {
            scopes.pop_back();
            current=missing;
            import_id=missing;
        }
        if (col>scopes.back().column) {
            if (import_id!=missing) import_items(row,0);
            else terms(row,0);
            return;
        }
        import_id=missing;
        declaration(row);
    }

    // Namespace imports bind to a unique file even for an empty module.
    void finish() {
        auto id=out.anchor("module");
        out.define(id,"includes:antt:"+module.root+":"+module.name);
        for (auto [child,pos]:top) out.local_link(id,child,pos,"contains");
    }
};
}

// The scanner works on borrowed lines and never executes AnTT or plug-ins.
void antt(const File& file,Output& out) {
    Lines lines(file.text);
    Scanner scanner(out,file.path);
    Row row;
    size_t depth=0;
    while (!lines.rest.empty()) {
        auto line=lines.next();
        tokenize(line,lines,depth,row);
        if (!row.empty()) scanner.consume(row);
    }
    if (depth) throw Invalid{};
    scanner.finish();
}
}
