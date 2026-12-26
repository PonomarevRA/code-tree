#include "rt_tokens.hpp"
#include "source_locations.hpp"
#include <unordered_set>

namespace ct::documents::rt {
using Map=std::unordered_map<View,String>;

// Paths are lexical project keys only. lib.rt and main.rt occupy the crate
// root, while x.rt and x/mod.rt both describe the module x.
static String parent(View path) {
    auto slash=path.rfind('/');
    return slash==View::npos?String{}:String(path.substr(0,slash));
}

// Cap expanded paths even when a short import alias occurs repeatedly.
static String join(View base,View name) {
    if (base.size()+name.size()>4096) throw Invalid{};
    return base.empty()?String(name):String(base)+"/"+String(name);
}

// Normalize the .rt suffix before deriving the module key.
static String module(View path) {
    path.remove_suffix(3);
    auto stem=path.substr(path.rfind('/')+1);
    if (stem=="main" || stem=="lib" || stem=="mod") return parent(path);
    return String(path);
}

struct Scope {
    String path;
    Map imports,ghosts;
};

class Scanner:private Tokens {
    Output& out;
    Locations pos;
    String crate,root;
    std::vector<std::pair<Id,Pos>> top_level;

    // Attach nested facts immediately and defer edges from the synthetic root.
    Id node(Id owner,size_t i,View name,View kind,View signature={}) {
        auto where=pos(at(i));
        Id id=out.node(where,name,kind,signature);
        if (owner!=missing) out.local_link(owner,id,where,"contains");
        else top_level.emplace_back(id,where);
        return id;
    }

    // The compiler requires a named parent for 'super'. Preserve an invalid
    // path above a known crate root. No indexed source may begin with '../'.
    String super_path(View path) const {
        if (path==".." || (path==crate && (crate=="src" || crate.ends_with("/src"))))
            return "..";
        return parent(path);
    }

    // A path's leading component may be a renamed import. Do not strip a
    // failed qualifier and then try a same-named function in this file.
    String resolve(const Scope& scope,View name) const {
        if (name=="crate") return crate;
        if (name=="super") return super_path(scope.path);
        if (name=="self") return scope.path;
        auto it=scope.imports.find(name);
        if (it!=scope.imports.end()) return it->second;
        return join(scope.path,name);
    }

    // A grouped 'self' binds the last written path segment. Keep its view
    // in the token buffer, since the expanded path is a temporary string.
    struct Prefix {
        String path;
        View last;
        bool exported;
    };

    // Export a binding as a separate 'uses' hop. Its target may be outside
    // this snapshot, so never claim that the import itself is a function.
    void bind_import(Scope& scope,Id owner,size_t i,const Prefix& prefix,View name) {
        if (name.empty()) return;
        Id id=node(owner,i,name,"import");
        out.use(id,pos(at(i)),name,"uses:rattle:symbol:"+prefix.path);
        if (name=="_") return;
        if (prefix.exported) {
            auto key=join(scope.path,name);
            if (key!=prefix.path) {
                out.define(id,"uses:rattle:symbol:"+key);
                out.forward("rattle:route:"+key,"rattle:route:"+prefix.path);
            }
        }
        auto [it,inserted]=scope.imports.try_emplace(name,prefix.path);
        if (!inserted && it->second!=prefix.path) it->second.clear();
    }

    // Expand grouped imports by sharing the parent path, with bounded nesting.
    void imports(Scope& scope,Id owner,size_t i,size_t end,Prefix prefix,unsigned depth=0) {
        if (depth>64) throw Invalid{};
        while (i<end) {
            if (at(i)=="{") {
                for (size_t j=i+1;j<next(i)-1;) {
                    size_t stop=j;
                    while (stop<next(i)-1 && at(stop)!=",") stop=next(stop);
                    imports(scope,owner,j,stop,prefix,depth+1);
                    j=stop+1;
                }
                return;
            }
            if (!identifier(at(i))) return;
            auto name=at(i);
            if (prefix.last.empty() && name=="crate") prefix.path=crate;
            else if (name=="super") prefix.path=super_path(prefix.path);
            else if (name!="self") prefix.path=join(prefix.path,name);
            if (at(i+1)=="::") { prefix.last=name; i+=2; continue; }
            if (name=="self") name=prefix.last;
            if (at(i+1)=="as" && identifier(at(i+2))) { i+=2; name=at(i); }
            bind_import(scope,owner,i,prefix,name);
            return;
        }
    }

    // Only local spec and proof exports have a matching source path.
    // Other crates' names depend on build metadata outside this file.
    void ghost_import(Scope& scope,Id owner,size_t open) {
        size_t end=next(open)-1,i=open+1;
        if (at(i)!="from") return;
        String source;
        for (++i;i<end && at(i)!="use";++i) {
            if (!identifier(at(i)) && at(i)!=".") return;
            source+=at(i);
            if (source.size()>4096) throw Invalid{};
        }
        if (i==end || source.empty()) return;
        View path=source;
        if (path.starts_with("Rattle.")) {
            path.remove_prefix(7);
            auto dot=path.find('.');
            if (dot==View::npos || (!root.empty() &&
                path.substr(0,dot)!=View(root).substr(root.rfind('/')+1))) return;
            path.remove_prefix(dot+1);
            if (path.starts_with("crate.")) path.remove_prefix(6);
        }
        if (path!="specs" && path!="proofs" &&
            !path.starts_with("specs.") && !path.starts_with("proofs.")) return;
        if (path.size()>4096) throw Invalid{};
        for (++i;i<end;++i) {
            if (!identifier(at(i))) continue;
            auto target=String(path)+"."+String(at(i));
            if (at(i+1)=="as" && identifier(at(i+2))) i+=2;
            auto id=node(owner,i,at(i),"import");
            out.use(id,pos(at(i)),at(i),"uses:antt:"+root+":"+target);
            scope.ghosts[at(i)]=std::move(target);
        }
    }

    // Qualified references and explicit ghost imports stay in the proof namespace.
    void antt(const Scope& scope,Id owner,size_t open) {
        for (size_t i=open+1;i<next(open)-1;++i) {
            auto name=at(i);
            if (!identifier(name) || at(i-1)==".") continue;
            String target;
            if (name=="specs" || name=="proofs") {
                if (at(i+1)!=".") continue;
                target=name;
            } else {
                auto it=scope.ghosts.find(name);
                if (it==scope.ghosts.end()) continue;
                target=it->second;
            }
            size_t first=i;
            String spelling(name);
            while (at(i+1)=="." && identifier(at(i+2))) {
                i+=2;
                target+=".";
                target+=at(i);
                spelling+=".";
                spelling+=at(i);
                if (target.size()>8192) throw Invalid{};
            }
            out.use(owner,pos(at(first)),spelling,"uses:antt:"+root+":"+target);
        }
    }

    // Returns the first token outside a recognized clause or the same
    // cursor if this is ordinary executable source.
    size_t contract(const Scope& scope,Id owner,size_t i) {
        size_t open=i+1;
        auto name=at(i);
        View kind="contract";
        if (clause(name)) {
            if (at(open)=="*") ++open;
            if (identifier(at(open))) ++open;
        } else if (name=="ghost") {
            if (!identifier(at(open))) return i;
            name=at(open);
            kind="ghost";
            open+=2;
        } else if (name=="prove" && at(open)=="!") {
            kind="proof";
            name="prove!";
            ++open;
        } else if (name=="for" && at(open).starts_with('"')) ++open;
        else return i;
        if (at(open)!="{" || !ant(open)) return i;
        String signature(name);
        if (kind=="contract" && open>i+1 && identifier(at(open-1)))
            signature+=" "+String(at(open-1));
        auto id=node(owner,i,name,kind,signature);
        antt(scope,id,open);
        return next(open);
    }

    // Skip nested generic arguments only in type or turbofish contexts.
    // Bound malformed lookahead so unmatched '<' cannot rescan the file.
    size_t generic(size_t i,size_t end) const {
        if (at(i)!="<") return i;
        size_t nesting=1;
        for (size_t j=i+1;j<end && j-i<=1024;j=next(j)) {
            if (at(j)=="<") ++nesting;
            else if (at(j)==">" && --nesting==0) return j+1;
            else if (at(j)==";") break;
        }
        return i;
    }

    // Tactic metadata is a named site. Other attributes are opaque token trees.
    size_t attribute(size_t i,Id owner) {
        size_t open=i+1+(at(i+1)=="!");
        if (at(open)!="[") return i+1;
        if (at(open+1)=="tactic" && at(open+2)=="(" && identifier(at(open+3)))
            node(owner,open+3,at(open+3),"tactic");
        return next(open);
    }

    // A re-export can rename either the function itself or the owner of a
    // member. Index both exact paths so an edit to either rebinds this caller.
    void call_site(Id owner,size_t i,const String& path) {
        auto base=parent(path);
        out.dependency("rattle:route:"+path);
        if (!base.empty()) out.dependency("rattle:route:"+base);
        out.use(owner,pos(at(i)),at(i),"rattle:fn:"+base+"::"+path.substr(path.rfind('/')+1));
    }

    // Preserve all qualified segments and require a call delimiter.
    // Only self has a statically known receiver without type inference.
    size_t call(const Scope& scope,Id owner,View receiver,size_t i,size_t end,
                const std::unordered_set<View>& locals) {
        auto name=at(i);
        if (at(i-1)=="::" || name=="if" || name=="while" || name=="for" ||
            name=="match" || name=="return" || name=="let" || name=="fn" ||
            name=="loop" || name=="in" || name=="else" || name=="break") return i+1;
        if (at(i+1)!="(" && at(i+1)!="::") return i+1;
        String path;
        bool ambiguous=false;
        if (at(i-1)==".") {
            if (at(i-2)!="self" || receiver.empty()) return i+1;
            path=join(receiver,name);
        } else {
            if (locals.contains(name)) return i+1;
            path=name=="Self"?String(receiver):resolve(scope,name);
            ambiguous=path.empty() && scope.imports.contains(name);
        }
        size_t p=i+1;
        while (at(p)=="::") {
            if (at(p+1)=="<") {
                auto after=generic(p+1,end);
                if (after==p+1) return after;
                p=after;
                continue;
            }
            if (!identifier(at(p+1))) break;
            i=p+1;
            name=at(i);
            if (name=="super") path=super_path(path);
            else path=join(path,name);
            p+=2;
        }
        if (p<end && at(p)=="(") {
            // Separate namespaces can import both a module and a function
            // with one spelling. Preserve the site without choosing by order.
            if (ambiguous) out.reference(owner,pos(at(i)),name,{});
            else call_site(owner,i,path);
        }
        return p;
    }

    // Analyze runtime expressions and closure contracts while ignoring macro input.
    void body(const Scope& scope,Id owner,View receiver,size_t start,size_t end,
              std::unordered_set<View>& locals) {
        // A let binding takes effect after its initializer and expires at the
        // close of the enclosing block. Keep only the names newly shadowed.
        struct Block { size_t first; View pending; };
        std::vector<Block> blocks{{0,{}}};
        std::vector<View> added;
        for (size_t i=start;i<end;) {
            if (at(i)=="#") { i=attribute(i,owner); continue; }
            if (auto after=contract(scope,owner,i); after!=i) { i=after; continue; }
            if (ant(i)) { i=next(i); continue; }
            if (at(i)=="{") blocks.push_back({added.size(),{}});
            else if (at(i)=="}" && blocks.size()>1) {
                while (added.size()>blocks.back().first) {
                    locals.erase(added.back());
                    added.pop_back();
                }
                blocks.pop_back();
            } else if (at(i)==";") {
                auto& pending=blocks.back().pending;
                if (!pending.empty() && locals.insert(pending).second) added.push_back(pending);
                pending={};
            }
            if (!identifier(at(i))) { ++i; continue; }
            if (at(i+1)=="!" && next(i+2)>i+3) { i=next(i+2); continue; }
            if (at(i)=="let") {
                // In 'let Pair(x) = ...' Pair is a constructor, not a local.
                size_t binding=i+1+(at(i+1)=="mut");
                auto after=at(binding+1);
                bool simple=after==":" || after=="=" || after==";";
                if (simple && identifier(at(binding)) && at(i-1)!="if" && at(i-1)!="while")
                    blocks.back().pending=at(binding);
            }
            i=call(scope,owner,receiver,i,end,locals);
        }
    }

    // Skip balanced groups and clauses to find the item body or terminator.
    size_t boundary(size_t i,size_t end) const {
        while (i<end && at(i)!=";" && (at(i)!="{" || ant(i))) i=next(i);
        return i;
    }

    // Parameter bindings mask bare calls. Contracts precede the runtime body.
    size_t function(const Scope& scope,Id owner,View receiver,size_t i,size_t end) {
        auto args=generic(i+2,end);
        if (args>=end || at(args)!="(") return i+1;
        auto stop=boundary(next(args),end);
        auto name=at(i+1);
        auto id=node(owner,i+1,name,receiver.empty()?"function":"method");
        String path(receiver.empty()?View(scope.path):receiver);
        const auto symbol=join(path,name);
        out.define(id,"rattle:fn:"+path+"::"+String(name));
        out.define(id,"uses:rattle:symbol:"+symbol);
        out.provide("rattle:route:"+symbol);
        std::unordered_set<View> locals;
        for (size_t j=args+1;j<next(args)-1;j=next(j)) {
            if (identifier(at(j)) && at(j+1)==":") locals.insert(at(j));
        }
        for (size_t j=next(args);j<stop;) {
            auto after=contract(scope,id,j);
            j=after!=j?after:next(j);
        }
        if (stop<end && at(stop)=="{")
            body(scope,id,receiver,stop+1,next(stop)-1,locals);
        return stop==end?end:next(stop);
    }

    // impl<T> SomeTrait for Foo<T> and impl<T> Foo<T> share the same
    // self type. In particular a method is never a bare module function.
    size_t implementation(const Scope& scope,Id owner,size_t i,size_t end,unsigned depth) {
        auto stop=boundary(i+1,end);
        if (stop==end || at(stop)!="{") return stop;
        size_t type=generic(i+1,stop);
        for (size_t j=type;j<stop;j=next(j)) {
            if (at(j)=="where") break;
            if (at(j)=="for") { type=j+1; break; }
        }
        while (type<stop && !identifier(at(type))) ++type;
        if (type>=stop) return next(stop);
        String path=resolve(scope,at(type));
        // Unresolved owners still have methods, isolated from free functions.
        if (path.empty()) path=join(scope.path,"<impl@"+std::to_string(i)+">");
        while (at(type+1)=="::" && identifier(at(type+2))) {
            type+=2;
            path=at(type)=="super"?super_path(path):join(path,at(type));
        }
        auto id=node(owner,i,at(type),"impl");
        // Methods can live in another file than their type declaration.
        out.provide("rattle:route:"+path);
        out.dependency("rattle:route:"+path);
        out.use(id,pos(at(type)),at(type),"uses:rattle:type:"+path);
        items(scope,id,path,stop+1,next(stop)-1,depth+1);
        return next(stop);
    }

    // Register each variant under its own enum. Only tuple shapes accept
    // parentheses, both in construction and destructuring patterns. The
    // resolver reports these references as uses, never as runtime calls.
    void variants(Id owner,View path,size_t start,size_t end) {
        for (size_t i=start;i<end;) {
            while (i<end && at(i)=="#") i=attribute(i,owner);
            auto name=at(i),shape=at(i+1);
            if (identifier(name) && (shape=="(" || shape=="{" || shape=="=" ||
                                     shape=="," || i+1==end)) {
                auto id=node(owner,i,name,"rattle-variant");
                auto symbol=join(path,name);
                out.define(id,"uses:rattle:symbol:"+symbol);
                if (shape=="(") {
                    out.provide("rattle:route:"+symbol);
                    out.define(id,"rattle:fn:"+String(path)+"::"+String(name));
                }
            }
            // Skip attributes, fields and discriminant expressions, including
            // their nested commas, before considering the next variant.
            while (i<end && at(i)!=",") {
                if (at(i)=="<" && at(i-1)=="::") {
                    auto after=generic(i,end);
                    if (after!=i) { i=after; continue; }
                }
                i=next(i);
            }
            if (i<end) ++i;
        }
    }

    // A module may have an inline body or be declared in a separate source.
    size_t declaration(const Scope& scope,Id owner,View receiver,size_t i,size_t end,unsigned depth) {
        auto kind=at(i),name=at(i+1);
        auto stop=boundary(i+2,end);
        auto path=join(receiver.empty()?View(scope.path):receiver,name);
        bool block=stop<end && at(stop)=="{";
        auto id=node(owner,i+1,name,kind=="mod"?"module":kind);
        if (kind=="mod" && !block) {
            out.use(id,pos(at(i+1)),name,"includes:rattle:module:"+path);
        } else {
            out.define(id,"uses:rattle:symbol:"+path);
            if (kind=="mod") {
                out.define(id,"includes:rattle:module:"+path);
                module_items(path,id,stop+1,next(stop)-1,depth+1);
            } else if (kind=="trait" || kind=="enum" || kind=="struct" ||
                       kind=="type" || kind=="union") {
                out.define(id,"uses:rattle:type:"+path);
                out.provide("rattle:route:"+path);
                if (kind=="struct" && at(generic(i+2,stop))=="(")
                    out.define(id,"rattle:fn:"+parent(path)+"::"+String(name));
                if (block && kind=="enum") variants(id,path,stop+1,next(stop)-1);
                else if (block && kind=="trait") items(scope,id,path,stop+1,next(stop)-1,depth+1);
                else if (block) {
                    for (size_t j=stop+1;j<next(stop)-1;) {
                        auto after=contract(scope,id,j);
                        j=after!=j?after:next(j);
                    }
                }
            }
        }
        return stop==end?end:next(stop);
    }

    // Walk one item list, descending only into recognized declaration bodies.
    void items(const Scope& scope,Id owner,View receiver,size_t start,size_t end,unsigned depth) {
        if (depth>64) throw Invalid{};
        for (size_t i=start;i<end;) {
            auto kind=at(i);
            if (kind=="#") { i=attribute(i,owner); continue; }
            if (kind=="ghost") {
                auto after=contract(scope,owner,i);
                i=after!=i?after:next(i+1);
                continue;
            }
            if (kind=="use") { i=boundary(i+1,end); continue; }
            if (kind=="extern" && at(i+1).starts_with('"') && at(i+2)=="{") {
                items(scope,owner,receiver,i+3,next(i+2)-1,depth+1);
                i=next(i+2);
                continue;
            }
            if (kind=="impl") {
                i=implementation(scope,owner,i,end,depth);
                continue;
            }
            if (!identifier(at(i+1))) { i=next(i); continue; }
            if (kind=="fn") i=function(scope,owner,receiver,i,end);
            else if (kind=="mod" || kind=="struct" || kind=="enum" || kind=="trait" ||
                     kind=="type" || kind=="union" || kind=="static" ||
                     (kind=="const" && at(i+2)==":"))
                i=declaration(scope,owner,receiver,i,end,depth);
            else i=next(i);
        }
    }

    // Imports are visible throughout the module, including preceding bodies.
    void module_items(const String& path,Id owner,size_t start,size_t end,unsigned depth) {
        // An exported alias can name the entire module. Select its functions
        // even on a caller-only edit that leaves the alias untouched.
        out.provide("rattle:route:"+path);
        Scope scope{path,{},{}};
        for (size_t i=start;i<end;i=next(i)) {
            if (at(i)=="use") {
                size_t stop=i+1;
                while (stop<end && at(stop)!=";") stop=next(stop);
                // Only public and crate-wide names are visible from every
                // sibling module. Restricted and private bindings stay local.
                bool exported=at(i-1)=="pub" || (at(i-4)=="pub" && at(i-3)=="(" &&
                                                at(i-2)=="crate" && at(i-1)==")");
                imports(scope,owner,i+1,stop,{path,{},exported});
                if (stop==end) break;
                i=stop;
            } else if (at(i)=="ghost" && at(i+1)=="{" && ant(i+1)) {
                ghost_import(scope,owner,i+1);
            }
        }
        items(scope,owner,{},start,end,depth);
    }
public:
    // Compute crate-local keys without opening imported files or evaluating code.
    Scanner(const File& file,Output& output):Tokens(file.text),out(output),pos(text) {
        View source=file.path;
        if (source.size()>4096) throw Invalid{};
        auto path=module(source);
        auto src=source.rfind("/src/");
        if (src!=View::npos) {
            root=source.substr(0,src);
            crate=source.substr(0,src+4);
        } else if (source.starts_with("src/")) crate="src";
        else root=crate=parent(source);
        module_items(path,missing,0,size(),0);
        // Allocate the file node last so a real declaration at 1:1 wins.
        auto anchor=out.anchor("module");
        for (auto [child,where]:top_level) out.local_link(anchor,child,where,"contains");
        out.define(anchor,"includes:rattle:module:"+path);
        out.define(anchor,"uses:rattle:symbol:"+path);
    }
};
}

namespace ct::documents {
// Publish native Rattle facts into the caller-owned document transaction.
void rattle(const File& file,Output& out) {
    rt::Scanner(file,out);
}
}
