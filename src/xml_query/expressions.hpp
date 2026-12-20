#pragma once
#include "lexer.hpp"
#include "source_locations.hpp"

namespace ct::documents::xmlq {
class Expressions {
    std::unordered_set<String> kinds;
    struct Local { View name; Id id; };
    std::vector<Local> locals;
    unsigned nesting=0;

    // Qualified names use namespace URI and local part, so callers can
    // import a module with a different prefix. Arity separates overloads.
    View kind(View family,View name,size_t arity) {
        if (name.size()>1024) throw Invalid{};
        auto prefix=name.find(':');
        View uri=prefix==View::npos?View{}:resolve(name.substr(0,prefix));
        if (uri.size()>1024) throw Invalid{};
        String key="xml-"+String(family)+"-"+std::to_string(arity)+":";
        if (prefix!=View::npos) key+=uri.empty()?"prefix:"+String(name.substr(0,prefix)):"uri:"+String(uri);
        return *kinds.insert(std::move(key)).first;
    }

    // Local names shadow top-level definitions. Dispatch directly to an
    // already emitted parameter even when two functions use the same name.
    void use_variable(Id owner,View name) {
        for (auto it=locals.rbegin();it!=locals.rend();++it) {
            if (it->name!=name) continue;
            out.local_link(owner,it->id,where(name),"uses");
            return;
        }
        use(owner,name,"var","uses");
    }

    // A binding enters scope only after its initializer. Commas between
    // bindings belong to the clause, not to nested function argument lists.
    size_t binding(const Tokens& t,size_t i,size_t end,Id owner) {
        auto name=t.at(i+1);
        size_t j=i+2;
        while (j<end && t.at(j)!="return" && t.at(j)!="where" && t.at(j)!="satisfies" &&
               t.at(j)!="for" && t.at(j)!="let" && t.at(j)!=",") j=t[j].next;
        auto id=node(owner,name,"xpath-binding");
        expression(t,i+2,j,id);
        local(name,id);
        return j;
    }
protected:
    const File& file;
    Output& out;
    Scope scope;
    Locations where;
    Id root;
    std::vector<std::pair<View,View>> namespaces;

    Expressions(const File& f,Output& o,View type):file(f),out(o),scope(o,f.path),
        where(f.text),root(page(o,f,type)) {}

    // The most recently entered element or declaration owns the prefix.
    View resolve(View prefix) const {
        for (auto it=namespaces.rbegin();it!=namespaces.rend();++it)
            if (it->first==prefix) return it->second;
        return {};
    }
    size_t level() const { return locals.size(); }
    void restore(size_t n) { locals.resize(n); }
    // Bound lexical lookup even for malformed, deeply nested input.
    void local(View name,Id id) {
        if (locals.size()>=1024) throw Invalid{};
        locals.push_back({name,id});
    }
    // All selector and declaration nodes belong to an explicit parent.
    Id node(Id owner,View name,View type) {
        auto pos=where(name);
        // Preserve the attribute coordinate while hiding predicates, quoted
        // values and entity references from the persisted node and child edge.
        if (type=="xslt-match" && name.find_first_of("['\"&(")!=View::npos) name="match";
        auto id=out.node(pos,name,type);
        out.child(owner,id,pos,name);
        return id;
    }
    // The import resolver receives the local name and expanded family.
    void define(Id id,View name,View family,size_t arity=0) {
        auto local=name.substr(name.rfind(':')+1);
        scope.define(id,kind(family,name,arity),local);
    }
    // Scope stores borrowed views until all direct imports are known.
    void use(Id owner,View name,View family,View relation,size_t arity=0) {
        auto local=name.substr(name.rfind(':')+1);
        scope.use(owner,where(name),local,kind(family,name,arity),relation);
    }

    // Import paths never leave the submitted path namespace. External
    // namespaces identify symbols but are never treated as retrieval URLs.
    void include(View name,View provider) {
        auto path=relative_file(file.path,name);
        if (path.empty() || document_provider(path)!=provider || path==file.path) return;
        scope.add(path);
        out.use(root,where(name),name,"includes:doc:"+path);
    }

    // Scan nested expressions without leaking bindings out of a group.
    // Only explicit axis and path steps are represented as selector nodes.
    void expression(const Tokens& t,size_t first,size_t end,Id owner) {
        // Nested binding initializers need a bound independent of brackets.
        if (++nesting>160) throw Invalid{};
        auto depth=level();
        bool clause=false;
        for (size_t i=first;i<end;) {
            auto text=t.at(i);
            size_t next=t[i].next;
            if (next>i+1) expression(t,i+1,next-1,owner);
            else if (text=="$" && i+1<end && t[i+1].name()) {
                auto prior=i>first?t.at(i-1):View{};
                if (prior=="for" || prior=="let" || prior=="some" || prior=="every" ||
                    (clause && prior==",")) {
                    clause=true;
                    next=binding(t,i,end,owner);
                } else {
                    use_variable(owner,t.at(i+1));
                    ++next;
                }
            } else if (text=="return" || text=="satisfies") clause=false;
            else if (text=="," && !clause) restore(depth);
            else if (t[i].name() && t.at(i+1)=="(") {
                if (text!="if" && text!="function" && text!="switch" && text!="typeswitch")
                    use(owner,text,"function","calls?",t.arity(i+1));
            } else if (t[i].name() && i>first && (t.at(i-1)=="/" || t.at(i-1)=="@" ||
                       (i>=first+2 && t.at(i-1)==":" && t.at(i-2)==":"))) {
                node(owner,text,t.at(i-1)=="@"?"xpath-attribute":"xpath-step");
            }
            i=next;
        }
        restore(depth);
        --nesting;
    }
};
}
