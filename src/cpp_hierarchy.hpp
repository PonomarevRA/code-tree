#pragma once
#include "extra_lexer.hpp"
#include "cpp_macro_index.hpp"
#include "preprocess.hpp"
#include <stdexcept>
#include <unordered_map>

namespace ct::extra {
// Nominal metadata lives in the ordinary declaration stream. The longest
// supported base chain and the number of emitted alternatives are bounded.
class CppHierarchy {
    static constexpr Id absent=UINT32_MAX;
    struct Type {
        Id id;
        String parent,wrapper,path;
        Id line;
        bool sealed,localWrapper;
        // Binding starts after all file facts are added and runs on one thread.
        mutable MacroForm proof=MacroForm::unknown;
    };
    struct Slot {
        String owner,shape;
        Id minimum,maximum,prototype;
        bool polymorphic,final;
    };
    using Types=std::unordered_map<String,Type>;
    Types types;
    std::unordered_map<String,std::vector<Slot>> methods;
    CppMacroIndex macros;

    // Duplicate types and an unknown nearest base are insufficient evidence.
    const Types::value_type* find(const String& owner) const {
        auto it=types.find(owner);
        if (it==types.end() || it->second.id==absent) return nullptr;
        return &*it;
    }

    // A simple unqualified base may be declared in an enclosing namespace.
    // An ambiguous inner match shadows outer matches.
    const Types::value_type* parent_of(const Types::value_type& entry) const {
        const auto& type=entry.second;
        if (type.parent.empty()) return nullptr;
        if (!type.wrapper.empty()) {
            if (type.proof==MacroForm::unknown)
                type.proof=macros.identity(type.path,type.wrapper,type.line,type.localWrapper)
                    ? MacroForm::identity : MacroForm::opaque;
            if (type.proof!=MacroForm::identity) return nullptr;
        }
        if (!type.parent.starts_with('?')) return find(type.parent);
        auto name=View(type.parent).substr(1);
        View scope=entry.first;
        scope.remove_suffix(1);
        for (unsigned depth=0;depth<48;++depth) {
            auto separator=scope.rfind('.');
            scope=scope.substr(0,separator==View::npos ? 0 : separator+1);
            String qualified(scope);
            qualified+=name;
            auto parent=types.find(qualified);
            if (parent!=types.end()) return parent->second.id==absent ? nullptr : &*parent;
            if (scope.empty()) return nullptr;
            scope.remove_suffix(1);
        }
        return nullptr;
    }

    // Accept complete single-inheritance chains up to a bounded depth.
    bool valid(const String& owner) const {
        auto t=find(owner);
        for (unsigned i=0;t && i<48;++i) {
            if (t->second.parent.empty()) return true;
            t=parent_of(*t);
            if (t && t->second.sealed) break;
        }
        return false;
    }

    // Overloaded declarations with equal admissible arity are deliberately
    // ambiguous. There is no attempt to infer conversions or alias types.
    static const Slot* unique(const std::vector<Slot>& slots,const String& owner,Id arity,
                              bool* declared=nullptr) {
        const Slot* answer=nullptr;
        for (const auto& slot:slots) {
            if (slot.owner!=owner) continue;
            if (declared) *declared=true;
            if (arity<slot.minimum || arity>slot.maximum) continue;
            if (answer) return nullptr;
            answer=&slot;
        }
        return answer;
    }

    // Validate the whole route to the *receiver*, not just the original
    // virtual declaration. This keeps sibling overrides out of narrowed calls.
    bool reachable(const Slot& slot,const String& receiver,const std::vector<Slot>& slots) const {
        if (!valid(slot.owner)) return false;
        auto t=find(slot.owner);
        while (t) {
            t=parent_of(*t);
            if (!t) break;
            if (t->first==receiver) return true;
            auto middle=unique(slots,t->first,slot.maximum);
            if (middle && middle->final) return false;
        }
        return false;
    }
public:
    // Index delivered C++ headers and source importers before resolving slots.
    void file(View path,View modules) { macros.add(path,modules); }
    void macro(View path,View name,View form) {
        if (form!="identity" && form!="opaque") throw std::runtime_error("bad C++ macro signature");
        macros.macro(path,name,form=="identity");
    }

    // Consume only scanner-owned records. No pseudo-symbols become callable.
    bool add(View path,View key,Id id,Id lo,Id hi) {
        bool type=key.starts_with("cpp:type:");
        if (!type && !key.starts_with("cpp:slot:")) return false;
        key.remove_prefix(9);
        auto separator=key.find('|');
        if (separator<2 || separator==View::npos) throw std::runtime_error("bad C++ type record");
        auto flags=key.front()-'0';
        auto name=key.substr(1,separator-1);
        auto tail=key.substr(separator+1);
        if (type) {
            auto marker=tail.find('|');
            auto wrapper=marker==View::npos ? View{} : tail.substr(marker+1);
            bool local=wrapper.starts_with('=');
            if (local) wrapper.remove_prefix(1);
            auto [it,first]=types.emplace(name,Type{id,String(tail.substr(0,marker)),String(wrapper),
                wrapper.empty() ? String{} : String(path),lo,bool(flags&2),local});
            if (!first) it->second.id=absent;
        } else {
            auto dot=name.rfind('.');
            if (dot==View::npos) throw std::runtime_error("bad C++ member record");
            methods[String(name.substr(dot+1))].push_back({String(name.substr(0,dot+1)),String(tail),
                lo,hi,(flags&4)?id:absent,bool(flags&1),bool(flags&2)});
        }
        return true;
    }

    // An explicit type edge uses the spelling and position of its base.
    Id parent(const String& owner) const {
        if (!valid(owner)) return absent;
        auto t=find(owner);
        auto base=t ? parent_of(*t) : nullptr;
        return base ? base->second.id : absent;
    }

    // Walk to the nearest declaration before checking arity. An overload
    // declared in the child hides all inherited overloads of that name.
    template<class Has,class Resolve>
    bool bind(View path,View spelling,Id arity,Id caller,Site site,Graph& graph,
              Has has,Resolve resolve) const {
        bool dynamic=spelling.starts_with("cpp:poly:") || spelling.starts_with("cpp:this:");
        bool bare=spelling.starts_with("cpp:bare:");
        bool temporary=spelling.starts_with("cpp:temp:");
        if (!dynamic && !bare && !temporary && !spelling.starts_with("cpp:member:")) return false;
        auto dot=spelling.rfind('.');
        auto offset=dynamic || bare || temporary ? 9u : 11u;
        if (dot==View::npos || dot<=offset) return false;
        String receiver(spelling.substr(offset,dot-offset+1));
        // A function with the same spelling can hide a class. A failed
        // temporary lookup keeps its private prefix and has no lexical fallback.
        if (!valid(receiver)) return false;
        if (temporary) {
            auto name=receiver.substr(0,receiver.size()-1);
            if (has("cpp:member:"+name) || has("native-cpp:"+String(path)+":"+name)) return false;
        }
        auto group=methods.find(site.name);
        const std::vector<Slot> empty;
        const auto& slots=group==methods.end()?empty:group->second;
        if (slots.size()>256) return false;
        String owner=receiver;
        const Slot* selected=nullptr;
        String member;
        for (;;) {
            member="cpp:member:"+owner+site.name;
            bool declared=false;
            selected=unique(slots,owner,arity,&declared);
            if (has(member) || selected) break;
            if (declared) {
                graph.nodes[caller].unresolved.push_back(std::move(site));
                return true;
            }
            auto t=find(owner);
            auto base=t ? parent_of(*t) : nullptr;
            if (!base) return false;
            owner=base->first;
        }
        Id direct=has(member)?resolve(member,site):selected->prototype;
        if (direct==absent) {
            graph.nodes[caller].unresolved.push_back(std::move(site));
            return true;
        }
        site.reason="lexical-candidate";
        graph.edges.push_back({caller,direct,site});
        if (!dynamic || !selected || selected->shape.empty() || selected->final)
            return true;
        // An implicit override remains virtual if a matching ancestor
        // introduced the slot. A by-value or explicitly qualified call
        // never reaches this branch.
        auto current=find(selected->owner);
        auto root=selected;
        while (!root->polymorphic) {
            current=current ? parent_of(*current) : nullptr;
            if (!current) return true;
            auto ancestor=unique(slots,current->first,selected->maximum);
            if (!ancestor) continue;
            if (ancestor->shape!=selected->shape || ancestor->final) return true;
            root=ancestor;
        }
        for (const auto& slot:slots) {
            if (slot.owner==receiver || slot.shape!=selected->shape ||
                unique(slots,slot.owner,selected->maximum)!=&slot || !reachable(slot,receiver,slots)) continue;
            auto key="cpp:member:"+slot.owner+site.name;
            Site target{site.line,site.column,site.name,"dispatches_to"};
            auto id=has(key)?resolve(key,target):slot.prototype;
            if (id!=absent && id!=direct) graph.edges.push_back({caller,id,std::move(target)});
        }
        return true;
    }
};
}
