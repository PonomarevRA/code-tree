#include "documents.hpp"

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

// A Rattle package has separate specs and proofs roots. A Lib file
// represents its enclosing module, including when indexing a crate alone.
struct Module {
    String root,name;
    explicit Module(View path) {
        if (!path.ends_with(".antt")) throw Invalid{};
        path.remove_suffix(5);
        auto dir=path.rfind('/');
        for (View folder:{"specs/","proofs/","src/"}) {
            auto start=path.rfind(folder);
            if (start==View::npos || (start && path[start-1]!='/')) continue;
            if (start) root=path.substr(0,start-1);
            path.remove_prefix(start+(folder=="src/"?folder.size():0));
            dir=View::npos;
            break;
        }
        if (dir!=View::npos) {
            root=path.substr(0,dir);
            path.remove_prefix(dir+1);
        }
        if (path.ends_with("/Lib")) path.remove_suffix(4);
        name=path;
        std::replace(name.begin(),name.end(),'/','.');
    }

    // Resolve only crate-relative modules with a known source location.
    // Compiler-generated needs, types and external packages stay symbolic.
    String imported(View path) const {
        if (path.starts_with("Rattle.")) {
            path.remove_prefix(7);
            auto dot=path.find('.');
            if (dot==View::npos) return {};
            if (!root.empty() && path.substr(0,dot)!=View(root).substr(root.rfind('/')+1)) return {};
            path.remove_prefix(dot+1);
            if (path.starts_with("crate.")) path.remove_prefix(6);
            if (path!="specs" && path!="proofs" &&
                !path.starts_with("specs.") && !path.starts_with("proofs.")) return {};
        } else if (path.starts_with("package.")) path.remove_prefix(8);
        else if (path.find('.')!=View::npos && !path.starts_with("specs.") &&
                 !path.starts_with("proofs.")) return {};
        return String(path);
    }
};

struct Import {
    Id node;
    String path;
};

struct Scope {
    Id column,owner;
    String prefix;
    View member;
    bool visible;
    std::unordered_map<View,Import> imports;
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
                out.use(source,tok.pos,tok.text,"uses:antt:"+module.root+":"+path);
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
        if (!import_path.empty())
            out.use(id,tok.pos,tok.text,"includes:antt:"+module.root+":"+import_path);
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
            else out.use(current,token.pos,text,"uses:antt:"+module.root+":"+target.path+String(text.substr(head.size())));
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
    void block(Id owner,String prefix,View member,bool visible) {
        if (prefix.size()>1024 || scopes.size()>=64) throw Invalid{};
        scopes.push_back({0,owner,std::move(prefix),member,visible,{}});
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
        if (head=="from" || head=="use") {
            current=missing;
            import(row,at,visible);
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
                else if (at+2==row.size())
                    out.use(current,tok.pos,tok.text,"includes:antt:"+module.root+":"+module.name+"."+String(tok.text));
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
        else if (kind.empty()) kind=module.name=="proofs" || module.name.starts_with("proofs.")
                                   ?"antt-proof":"antt-definition";
        size_t end=type || scope.member.empty()?at+1:colon;
        for (size_t i=at;i<end;++i) {
            auto tok=row[i];
            current=add(tok,kind);
            auto [it,ok]=locals.emplace(scope.prefix+String(tok.text),current);
            if (!ok) it->second=missing;
            if (visible || (scope.member=="antt-constructor" && scope.visible))
                out.define(current,symbol(tok.text));
        }
        terms(row,type?at+1:colon+1);
        if (type) {
            String prefix=scope.prefix;
            if (head=="record") prefix+=String(row[at].text)+".";
            block(current,std::move(prefix),head=="data"?"antt-constructor":"antt-field",visible);
        }
    }

public:
    Scanner(Output& output,View path):out(output),module(path) {}

    // Align declarations on their first token, including modifiers.
    void consume(const Row& row) {
        Id col=row.front().pos.column;
        if (scopes.empty()) scopes.push_back({col,missing,{},{},true,{}});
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
