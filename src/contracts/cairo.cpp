#include "contracts/chain_tokens.hpp"

namespace ct::documents {
namespace {
using namespace chains;

struct Module {
    Id owner;
    Names fields,methods,events;
    std::vector<Body> bodies;
};

class Cairo : public Tokens {
    Output& out;

    // Attach only adjacent attributes, allowing visibility and other attributes.
    bool annotated(size_t i,View name) const {
        if (at(i-1)=="pub") --i;
        while (i && at(i-1)=="]") {
            // Attributes in this dialect contain a name or a short path.
            size_t start=i-1;
            while (start && i-start<32 && at(start)!="[") --start;
            if (!start || at(start-1)!="#" || at(start)!="[") break;
            if (at(start+1)==name && i==start+3) return true;
            if (at(start+1)=="starknet" && at(start+2)=="::" && at(start+3)==name && i==start+5)
                return true;
            i=start-1;
        }
        return false;
    }

    // Retain the storage root separately from its fields so that identical
    // names in different modules never share a storage namespace.
    void storage(Module& module,size_t name,size_t open) {
        auto id=out.node(pos(name),at(name),"storage");
        out.local_link(module.owner,id,pos(name),"contains");
        for (size_t i=open+1;i<next(open)-1;i=next(i)) {
            if (!word(i) || at(i+1)!=":") continue;
            auto field=out.node(pos(i),at(i),"storage-field");
            module.fields.add(at(i),field);
            out.local_link(id,field,pos(i),"contains");
        }
    }

    // Record complete definitions inside the module and its impl bodies.
    void declarations(Module& module,size_t start,size_t end,bool impl) {
        for (size_t i=start;i<end;) {
            auto kind=at(i);
            if ((kind!="fn" && kind!="struct" && kind!="impl") || !word(i+1)) {
                i=next(i);
                continue;
            }
            auto open=boundary(i+2,end);
            if (open==end) throw Invalid{};
            if (at(open)=="{") {
                if (kind=="impl") {
                    if (!impl) declarations(module,open+1,next(open)-1,true);
                } else if (kind=="fn") {
                    auto id=out.node(pos(i+1),at(i+1),annotated(i,"constructor")?"constructor":"function");
                    module.methods.add(at(i+1),id);
                    module.bodies.push_back({id,open+1,next(open)-1});
                    out.local_link(module.owner,id,pos(i+1),"contains");
                } else if (at(i+1)=="Storage" && annotated(i,"storage")) {
                    storage(module,i+1,open);
                } else {
                    auto id=out.node(pos(i+1),at(i+1),"struct");
                    module.events.add(at(i+1),id);
                    out.local_link(module.owner,id,pos(i+1),"contains");
                }
            }
            i=next(open);
        }
    }

    // Read through maps, vectors and nested fields. Methods outside the
    // known storage access chain must not imply access to the root field.
    void access(Id from,Id field,size_t name) {
        size_t i=name+1;
        for (unsigned depth=0;depth<16 && at(i)=="." && word(i+1);++depth) {
            auto method=at(i+1);
            i+=2;
            if (at(i)!="(") continue;
            if (method=="entry" || method=="at") {
                i=next(i);
                continue;
            }
            if (method=="read" || method=="write")
                out.local_link(from,field,pos(name),method=="read"?"reads":"writes");
            return;
        }
    }

    // Restrict calls and storage reads to the current module. Foreign
    // dispatchers and other objects are not evidence for local methods.
    void bind(const Module& module,const Body& body) {
        for (size_t i=body.start;i<body.end;++i) {
            if (!word(i)) continue;
            bool member=at(i-1)==".";
            if ((member && at(i-2)!="self") || at(i-1)=="::") continue;
            if (member) {
                auto field=module.fields.find(at(i));
                if (field!=missing) access(body.id,field,i);
            }
            if (at(i+1)!="(") continue;
            if (member && at(i)=="emit") {
                size_t name=i+2;
                if (at(name)=="Event" && at(name+1)=="::") name+=2;
                auto event=module.events.find(at(name));
                if (event!=missing && (at(name+1)=="{" || at(name+1)=="("))
                    out.local_link(body.id,event,pos(name),"emits");
                continue;
            }
            auto to=module.methods.find(at(i));
            if (to!=missing) out.local_link(body.id,to,pos(i),"calls");
        }
    }
public:
    Cairo(const File& f,Output& output):Tokens(f.text),out(output) {}
    // A regular Cairo module called Storage is not a Starknet contract.
    void scan() {
        for (size_t i=0;i<size();++i) {
            if (at(i)!="mod" || !annotated(i,"contract") || !word(i+1) || at(i+2)!="{") continue;
            auto owner=out.node(pos(i+1),at(i+1),"contract");
            Module module{owner,{},{},{},{}};
            declarations(module,i+3,next(i+2)-1,false);
            for (const auto& body:module.bodies) bind(module,body);
            i=next(i+2)-1;
        }
    }
};
}

void cairo(const File& file,Output& out) {
    try { Cairo(file,out).scan(); }
    catch (const extra::Invalid&) { throw Invalid{}; }
}
}
