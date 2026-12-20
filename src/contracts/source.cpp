#include "documents.hpp"
#include "dispatch.hpp"
#include "extra_lexer.hpp"
#include "python_lexer.hpp"
#include <unordered_set>

namespace ct::documents {
namespace {
// Direct source mode deliberately binds only unique declarations in the
// current scope or explicitly imported bases. Solc handles overloads and dispatch.
struct Names {
    std::unordered_map<View,Id> ids;
    void add(View name,Id id) {
        auto [it,unique]=ids.emplace(name,id);
        if (!unique) it->second=missing;
    }
    Id find(View name) const {
        auto it=ids.find(name);
        return it==ids.end()?missing:it->second;
    }
};

struct Scope {
    Output& out;
    Id owner;
    Names methods,state,events,modifiers,types;
    std::unordered_map<Id,size_t> arities;
    Scope(Output& out,Id owner):out(out),owner(owner) {}

    template<class Token>
    Id add(const Token& t,View kind,Names* names=nullptr) {
        Pos p{t.line,t.column};
        auto id=out.node(p,t.text,kind);
        if (owner!=missing) out.local_link(owner,id,p,"contains");
        if (names) names->add(t.text,id);
        return id;
    }

    template<class Token>
    void link(Id from,const Token& t,const Names& names,View relation) {
        auto target=names.find(t.text);
        if (target!=missing) out.local_link(from,target,{t.line,t.column},relation);
    }

    // Plain assignment and delete write only. Updates also read the old value.
    template<class Token>
    void access(Id from,const Token& t,bool write,bool update) {
        if (!write || update) link(from,t,state,"reads");
        if (write || update) link(from,t,state,"writes");
    }
};

// Vyper only binds explicit module imports. Resolve an absolute module
// name against the indexed path. A missing dependency remains unresolved.
using Aliases=std::unordered_map<View,String>;
void vyper_import(py::Tokens row,Aliases& aliases) {
    if (row.size()<2 || (row[0].text!="import" && row[0].text!="from")) return;
    String path;
    View alias;
    for (size_t i=1;i<row.size();++i) {
        auto text=row[i].text;
        if (text=="as" && i+2==row.size()) { alias=row[i+1].text; break; }
        if (text=="." || text=="import") continue;
        if (!row[i].word || path.size()+text.size()>4096) return;
        if (!path.empty()) path+='/';
        path+=text;
        alias=text;
    }
    if (!alias.empty()) aliases[alias]=std::move(path);
}

// Follow index chains without treating writes to an element as a write to
// the index expression. Skip all balanced subexpressions in each key.
size_t after_keys(py::Tokens row,size_t i) {
    while (i<row.size() && row[i].text=="[") {
        auto depth=row[i++].depth;
        while (i<row.size() && row[i].depth>depth) ++i;
        if (i<row.size() && row[i].text=="]") ++i;
    }
    return i;
}

// Reuse Python's indentation, multiline strings and balanced logical lines.
// Keep only one statement in memory per pass.
void vyper(const File& file,Output& out) {
    Scope scope(out,missing);
    Aliases aliases;
    auto module=file.path.substr(0,file.path.rfind('.'));
    std::vector<py::Token> row;
    for (int pass=0;pass<2;++pass) {
        py::Lexer lexer(file.text);
        Id indent=0,owner=missing;
        while (lexer.next(row,indent)) {
            auto word=[&](size_t i) { return i<row.size()?row[i].text:View{}; };
            if (!indent) {
                owner=missing;
                auto head=word(0);
                if (row.size()<2) continue;
                if (head=="def") {
                    if (!pass) scope.add(row[1],word(1)=="__init__"?"constructor":"function",&scope.methods);
                    else owner=scope.methods.find(word(1));
                } else if (!pass) {
                    if (head=="event") {
                        Id id=scope.add(row[1],"event",&scope.events);
                        out.define(id,"emits:vyper:"+module+":"+String(word(1)));
                    } else if (head=="import" || head=="from") vyper_import(row,aliases);
                    else if (head=="struct" || head=="interface" || head=="flag") scope.add(row[1],head);
                    else if (word(1)==":" && row[0].word && head!="implements" && head!="uses" &&
                             head!="initializes" && head!="exports")
                        scope.add(row[0],word(2)=="constant"?"constant":"state-variable",&scope.state);
                }
                continue;
            }
            if (owner==missing) continue;
            for (size_t i=0;i<row.size();++i) {
                if (word(i)=="log" && word(i+2)=="(")
                    scope.link(owner,row[i+1],scope.events,"emits");
                if (word(i)=="log" && word(i+2)=="." && word(i+4)=="(") {
                    auto alias=aliases.find(word(i+1));
                    if (alias!=aliases.end()) {
                        auto& event=row[i+3];
                        out.use(owner,{event.line,event.column},event.text,
                                "emits:vyper:"+alias->second+":"+String(event.text));
                    }
                }
                if (word(i)!="self" || word(i+1)!="." || i+2>=row.size()) continue;
                auto& t=row[i+2];
                if (word(i+3)=="(") scope.link(owner,t,scope.methods,"calls");
                else {
                    auto op=word(after_keys(row,i+3));
                    bool update=op.size()==2 && op[1]=='=' && View("+-*/%&|^").find(op[0])!=View::npos;
                    scope.access(owner,t,op=="=",update);
                }
            }
        }
    }
}

using Token=extra::Token;
struct Body { Id id; size_t args,start,end; };
class Braces {
    const std::vector<Token> tokens;
    Output& out;
    bool move;
    Names contracts;
    View path;
    Aliases imports;
    size_t import_budget=4u<<20;
    std::vector<std::pair<Id,size_t>> bases;

    View at(size_t i) const { return i<tokens.size()?tokens[i].text:View{}; }
    bool word(size_t i) const { return !at(i).empty() && extra::initial(at(i).front()); }
    // Skip balanced groups when finding declaration boundaries.
    size_t next(size_t i) const {
        auto mate=tokens[i].mate;
        return mate!=extra::none && mate>i?mate+1:i+1;
    }
    size_t boundary(size_t i,size_t end) const {
        while (i<end && at(i)!="{" && at(i)!=";") i=next(i);
        return i;
    }
    size_t generic(size_t i,size_t end) const {
        if (at(i)!="<") return i;
        size_t depth=1;
        for (size_t j=i+1;j<end && j-i<512;++j) {
            if (at(j)=="<") ++depth;
            if (at(j)==">" && !--depth) return j+1;
        }
        return i;
    }

    // Identify the operator after mapping keys and member selections.
    void storage(Scope& scope,Id id,size_t i,size_t end,bool tuple_write) const {
        size_t j=i+1;
        while (j<end) {
            if (at(j)=="[") j=next(j);
            else if (at(j)=="." && word(j+1)) j+=2;
            else break;
        }
        auto op=at(j);
        bool assignment=op=="=" && at(j+1)!="=";
        bool compound=op.size()==1 && View("+-*/%&|^").find(op[0])!=View::npos && at(j+1)=="=";
        bool postfix=(op=="+" || op=="-") && at(j+1)==op;
        bool prefix=(at(i-1)=="+" || at(i-1)=="-") && at(i-2)==at(i-1);
        scope.access(id,tokens[i],tuple_write || assignment || at(i-1)=="delete",compound || postfix || prefix);
    }

    // Resolve local Move calls, emitted event structs and resource operations.
    void move_site(Scope& scope,Id id,size_t i,size_t end) const {
        auto name=at(i);
        size_t open=generic(i+1,end);
        if (at(open)!="(") return;
        if (name=="emit" && at(i-1)=="::" && at(i-2)=="event" && word(open+1))
            scope.link(id,tokens[open+1],scope.events,"emits");
        if (at(i+1)=="<" && word(i+2)) {
            if (name=="borrow_global" || name=="exists") scope.link(id,tokens[i+2],scope.types,"reads");
            if (name=="move_from" || name=="move_to") scope.link(id,tokens[i+2],scope.types,"writes");
            if (name=="borrow_global_mut") scope.link(id,tokens[i+2],scope.types,"uses");
        }
        if (at(i-1)!="::" && at(i-1)!=".") scope.link(id,tokens[i],scope.methods,"calls");
    }

    // Count arguments at one nesting level. Reject arity mismatches even
    // when only one local candidate is visible (a base may have overloads).
    size_t arity(size_t open) const {
        auto close=tokens[open].mate;
        size_t count=close==open+1?0:1;
        for (size_t j=open+1;j<close;j=next(j)) if (at(j)==",") ++count;
        return count;
    }

    // Keep mapping keys on the read side of destructuring assignments.
    void tuple_targets(size_t open,std::unordered_set<size_t>& targets) const {
        auto close=tokens[open].mate;
        if (at(close+1)!="=" || at(close+2)=="=") return;
        for (size_t j=open+1;j<close;j=next(j))
            if ((j==open+1 || at(j-1)==",") && word(j)) targets.insert(j);
    }

    // A parameter or simple local declaration can hide a state variable.
    // Suppress ambiguous source-only matches for the rest of this body.
    void body(Scope& scope,Body b) const {
        std::unordered_set<View> shadow;
        std::unordered_set<size_t> tuple_writes;
        if (!move && b.args<b.start && at(b.args)=="(") {
            for (size_t i=b.args+1;i<tokens[b.args].mate;i=next(i))
                if (word(i) && word(i-1)) shadow.insert(at(i));
            for (size_t i=next(b.args);i<b.start;i=next(i))
                if (word(i)) scope.link(b.id,tokens[i],scope.modifiers,"applies_modifier");
        }
        for (size_t i=b.start+1;i<b.end;++i) {
            if (!move && at(i)=="(") tuple_targets(i,tuple_writes);
            if (!move && at(i)=="assembly") {
                auto open=boundary(i,b.end);
                if (open<b.end && at(open)=="{") i=tokens[open].mate;
                continue;
            }
            if (!word(i)) continue;
            if (move) { move_site(scope,b.id,i,b.end); continue; }
            if (at(i-1)==".") continue;
            if (at(i-1)=="emit") scope.link(b.id,tokens[i],scope.events,"emits");
            else if (at(i+1)=="(") {
                auto id=scope.methods.find(at(i));
                auto params=scope.arities.find(id);
                if (params!=scope.arities.end() && params->second==arity(i+1))
                    scope.link(b.id,tokens[i],scope.methods,"calls");
            }
            else if (scope.state.find(at(i))!=missing) {
                if (word(i-1) && at(i-1)!="return" && at(i-1)!="delete" && at(i-1)!="is")
                    shadow.insert(at(i));
                if (!shadow.contains(at(i))) storage(scope,b.id,i,b.end,tuple_writes.contains(i));
            }
        }
    }

    // A struct field ends in a name and semicolon. An enum entry is
    // separated by commas. Ignore nested mapping and function parameters.
    void fields(Id owner,View kind,size_t open) {
        Scope scope(out,owner);
        size_t last=open,end=tokens[open].mate;
        for (size_t i=open+1;i<end;i=next(i)) {
            if (word(i)) last=i;
            if (kind=="enum" && word(i)) scope.add(tokens[i],"enum-value");
            if (kind=="struct" && at(i)==";" && last!=open) {
                scope.add(tokens[last],"field");
                last=open;
            }
        }
    }

    // Normalize relative import names lexically. Never consult the filesystem.
    // Only explicit names are candidates. Conflicting aliases remain unresolved.
    size_t import_names(size_t start) {
        size_t end=start;
        while (end<tokens.size() && at(end)!=";") end=next(end);
        if (end==tokens.size()) throw Invalid{};
        if (at(start)!="{" || at(end-2)!="from" || !tokens[end-1].literal) return end+1;
        auto spec=at(end-1);
        if (spec.size()<3 || spec.size()>4096 || spec.find('\\')!=View::npos) return end+1;
        spec.remove_prefix(1);
        spec.remove_suffix(1);
        fs::path source(spec);
        if (spec.starts_with("./") || spec.starts_with("../")) source=fs::path(path).parent_path()/source;
        auto normalized=source.lexically_normal().generic_string();
        if (source.is_absolute() || normalized.starts_with("../") || normalized.size()>4096) return end+1;
        for (size_t j=start+1;j<tokens[start].mate;++j) {
            if (!word(j)) continue;
            auto name=at(j);
            if (at(j+1)=="as" && word(j+2)) j+=2;
            size_t cost=normalized.size()+name.size()+at(j).size()+96;
            if (cost>import_budget) throw Invalid{};
            import_budget-=cost;
            auto [it,unique]=imports.emplace(at(j),solidity::contract_key(normalized,name));
            if (!unique) it->second.clear();
        }
        return end+1;
    }

    // Register module members before examining any body, including forward calls.
    void members(Id parent,size_t start,size_t end,View type={}) {
        solidity::Variables state;
        Scope scope(out,parent);
        std::vector<Body> bodies;
        bool event=false;
        for (size_t i=start;i<end;) {
            if (at(i)=="#" && at(i+1)=="[") {
                event=event || at(i+2)=="event";
                i=next(i+1);
                continue;
            }
            size_t stop=boundary(i,end);
            if (stop>=end) break;
            size_t head=i;
            if (move) while (head<stop && at(head)!="fun" && at(head)!="struct" &&
                              at(head)!="enum" && at(head)!="const") head=next(head);
            auto kind=at(head);
            size_t name=head+1;
            if (head<stop && (kind=="function" || kind=="fun" || kind=="modifier" ||
                              kind=="constructor" || kind=="fallback" || kind=="receive")) {
                if (kind=="constructor" || kind=="fallback" || kind=="receive") name=head;
                if (word(name)) {
                    auto id=scope.add(tokens[name],kind=="fun"?"function":kind,
                                      kind=="modifier"?&scope.modifiers:&scope.methods);
                    if (!move && at(name+1)=="(") {
                        auto count=arity(name+1);
                        scope.arities.emplace(id,count);
                        if (kind=="function" && !type.empty()) {
                            bool visible=false;
                            for (auto j=next(name+1);j<stop;j=next(j))
                                if (at(j)=="external" || at(j)=="public") visible=true;
                            if (visible) out.define(id,"method:"+solidity::contract_key(path,type)+":"+
                                                  String(at(name)),Id(count));
                        }
                    }
                    if (at(stop)=="{") bodies.push_back({id,name+1,stop,tokens[stop].mate});
                }
            } else if (head<stop && word(name) && (kind=="event" || kind=="error" || kind=="struct" ||
                                                    kind=="enum" || kind=="const" || kind=="type")) {
                if (event || kind=="event") scope.add(tokens[name],"event",&scope.events);
                else {
                    Id id=scope.add(tokens[name],kind,&scope.types);
                    if (!move && at(stop)=="{" && (kind=="struct" || kind=="enum")) fields(id,kind,stop);
                }
            } else if (!move && kind!="using" && at(stop)==";") {
                size_t j=i,last=i;
                for (;j<stop && at(j)!="=";j=next(j)) if (word(j)) last=j;
                if (last!=i) {
                    Id id=scope.add(tokens[last],parent==missing?"constant":"state-variable",&scope.state);
                    View declared=at(i+1)=="["?View{}:at(i);
                    state[at(last)]={declared,last,id};
                }
            }
            event=false;
            i=next(stop);
        }
        for (auto b:bodies) {
            body(scope,b);
            if (!move) solidity::Dispatch(tokens,out,b.id,state,imports,type).scan(b.args,b.start+1,b.end);
        }
    }

public:
    Braces(const File& file,Output& output,bool is_move):
        tokens(extra::Lexer(file.text,extra::Language::java).run()),out(output),move(is_move),path(file.path) {}

    // Module names can be address-qualified in Move. Solidity bases are
    // resolved after all contracts in this file have been declared.
    void scan() {
        Scope top(out,missing);
        struct Contract { Id id; size_t name,open; };
        std::vector<Contract> delayed;
        for (size_t i=0;i<tokens.size();) {
            auto kind=at(i);
            if (!move && kind=="import") { i=import_names(i+1); continue; }
            if (!move && (kind=="function" || kind=="struct" || kind=="enum" || kind=="type" ||
                          kind=="event" || kind=="error" || at(i+1)=="constant")) {
                auto stop=boundary(i,tokens.size());
                if (stop==tokens.size()) break;
                members(missing,i,next(stop));
                i=next(stop);
                continue;
            }
            if (!(move?kind=="module":kind=="contract" || kind=="interface" || kind=="library")) {
                i=next(i);
                continue;
            }
            size_t name=i+1;
            if (move) while (at(name+1)=="::") name+=2;
            if (!word(name)) { ++i; continue; }
            auto stop=boundary(name+1,tokens.size());
            if (stop==tokens.size()) throw Invalid{};
            auto id=top.add(tokens[name],kind,&contracts);
            if (!move) {
                auto key=solidity::contract_key(path,at(name));
                out.define(id,"inherits:"+key);
                auto [it,unique]=imports.emplace(at(name),std::move(key));
                if (!unique) it->second.clear();
            }
            if (!move && at(name+1)=="is") {
                for (size_t j=name+2;j<stop;j=next(j))
                    if (word(j) && (at(j-1)=="is" || at(j-1)==",") && at(j+1)!=".")
                        bases.emplace_back(id,j);
            }
            if (!move && at(stop)=="{") delayed.push_back({id,name,stop});
            else if (at(stop)=="{") members(id,stop+1,tokens[stop].mate);
            else if (move) { members(id,stop+1,tokens.size()); break; }
            i=next(stop);
        }
        // Resolve receiver types only once all local and imported names are known.
        for (auto c:delayed) members(c.id,c.open+1,tokens[c.open].mate,at(c.name));
        for (auto [id,i]:bases) {
            auto imported=imports.find(at(i));
            if (imported==imports.end() || imported->second.empty()) continue;
            if (contracts.ids.contains(at(i))) top.link(id,tokens[i],contracts,"inherits");
            else out.use(id,{tokens[i].line,tokens[i].column},at(i),"inherits:"+imported->second);
        }
    }
};
}

// Reuse shared bounded tokenizers, translating their errors at file granularity.
void contracts(const File& file,Output& out,View provider) {
    try {
        if (provider=="native-vyper") vyper(file,out);
        else Braces(file,out,provider=="native-move").scan();
    } catch (const py::InvalidSource&) { throw Invalid{}; }
      catch (const extra::Invalid&) { throw Invalid{}; }
}
}
