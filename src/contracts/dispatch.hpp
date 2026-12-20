#pragma once
#include "documents.hpp"
#include "extra_lexer.hpp"
#include "operations.hpp"

namespace ct::documents::solidity {
// Identical keys in two compilation units must never bind by spelling alone.
// Imported aliases are translated to the original path and declaration.
inline String contract_key(View path,View type) {
    return "solidity:"+String(path)+":"+String(type);
}

struct Receiver {
    View type;
    size_t declaration;
    Id target=missing;
};
using Variables=std::unordered_map<View,Receiver>;

// Only statically known receivers generate dispatch facts. A low-level
// call points to its address binding, never to a guessed runtime method.
class Dispatch {
    const std::vector<extra::Token>& tokens;
    Output& out;
    Id owner;
    struct Binding { View name; Receiver value; size_t previous; };
    std::vector<Binding> bindings;
    std::unordered_map<View,size_t> active;
    Variables& state;
    const std::unordered_map<View,String>& types;
    View self;

    View at(size_t i) const { return i<tokens.size()?tokens[i].text:View{}; }
    Pos pos(size_t i) const { return {tokens[i].line,tokens[i].column}; }
    bool word(size_t i) const { return !at(i).empty() && extra::initial(at(i).front()); }
    size_t next(size_t i) const {
        auto mate=tokens[i].mate;
        return mate!=extra::none && mate>i?mate+1:i+1;
    }

    Receiver* receiver(View name) {
        if (auto it=active.find(name);it!=active.end()) return &bindings[it->second].value;
        if (auto it=state.find(name);it!=state.end()) return &it->second;
        return nullptr;
    }

    // A parameter or local gets a public identity only when it supplies
    // a call address. Parameters of unrelated functions stay private.
    void indirect(Receiver& value,size_t site) {
        auto relation=ct::solidity::operation(at(site));
        if (relation.empty()) return;
        if (value.target==missing) {
            auto point=pos(value.declaration);
            value.target=out.node(point,at(value.declaration),"address-target");
            out.local_link(owner,value.target,point,"contains");
        }
        out.local_link(owner,value.target,pos(site),relation);
    }

    // Recognize a single name in the second Yul argument. Bind only a
    // Solidity address parameter, excluding computed addresses and slots.
    void assembly(size_t begin,size_t end) {
        for (size_t j=begin;j+2<end;++j) {
            if ((at(j)!="delegatecall" && at(j)!="call" && at(j)!="staticcall") ||
                at(j+1)!="(") continue;
            auto args=j+1,close=tokens[args].mate;
            size_t second=args+1;
            while (second<close && at(second)!=",") second=next(second);
            ++second;
            if (second+1>=close || at(second+1)!="," || !word(second)) continue;
            if (!active.contains(at(second))) continue;
            auto& binding=bindings[active.at(at(second))].value;
            if (binding.type=="address" || types.contains(binding.type)) indirect(binding,j);
        }
    }

    // Return the receiver type for a direct variable, this, a type alias,
    // or an explicit contract conversion. Qualification chains are opaque.
    View resolve(size_t dot,size_t site) {
        auto i=dot-1;
        if (at(i)==")") {
            auto open=tokens[i].mate;
            if (open<1 || at(open-2)=="." || open+1==i || !word(open-1)) return {};
            if (at(open-1)=="address" && i==open+2) {
                if (auto r=receiver(at(open+1));r && (r->type=="address" || types.contains(r->type)))
                    indirect(*r,site);
                return {};
            }
            if (receiver(at(open-1))) return {};
            return at(open-1);
        }
        if (!word(i) || at(i-1)==".") return {};
        if (at(i)=="this") return self;
        auto r=receiver(at(i));
        if (!r) return at(i);
        if (r->type!="address") return r->type;
        indirect(*r,site);
        return {};
    }

    // Preserve the previous receiver when a nested block shadows a variable.
    // Stack offsets, unlike pointers, survive vector growth.
    void bind(size_t type,size_t name) {
        if (!word(name)) return;
        auto it=active.emplace(at(name),extra::none).first;
        bindings.push_back({at(name),{at(type),name},it->second});
        it->second=bindings.size()-1;
    }

    void leave(size_t mark) {
        while (bindings.size()>mark) {
            const auto& binding=bindings.back();
            if (binding.previous==extra::none) active.erase(binding.name);
            else active[binding.name]=binding.previous;
            bindings.pop_back();
        }
    }

public:
    Dispatch(const std::vector<extra::Token>& input,Output& output,Id caller,Variables& fields,
             const std::unordered_map<View,String>& declarations,View contract):
        tokens(input),out(output),owner(caller),state(fields),types(declarations),self(contract) {}

    // Header annotations and declarations are read once per body. Imported
    // methods use the same arity-aware dependency index as other native calls.
    void scan(size_t args,size_t begin,size_t end) {
        if (at(args)=="(") {
            auto stop=tokens[args].mate;
            for (size_t j=args+1;j<stop;) {
                size_t type=j;
                while (j<stop && at(j)!=",") j=next(j);
                if (j>type+1 && at(type+1)!="[") bind(type,j-1);
                ++j;
            }
        }
        std::vector<size_t> marks;
        for (size_t i=begin;i<end;++i) {
            if (at(i)=="{") marks.push_back(bindings.size());
            if (at(i)=="}" && !marks.empty()) {
                leave(marks.back());
                marks.pop_back();
            }
            if (at(i)=="assembly") {
                while (i<end && at(i)!="{" && at(i)!=";") ++i;
                if (i<end && at(i)=="{") {
                    auto close=tokens[i].mate;
                    assembly(i+1,close);
                    i=close;
                }
                continue;
            }
            if (word(i) && at(i-1)!="." && at(i)!="return" && at(i)!="emit" && at(i)!="delete") {
                auto name=i+1+(at(i+1)=="payable");
                if (word(name) && (at(name+1)=="=" || at(name+1)==";")) bind(i,name);
            }
            if (at(i)!="." || !word(i+1)) continue;
            auto open=i+2;
            if (at(open)=="{") open=next(open);
            if (at(open)!="(" || tokens[open].mate>=end) continue;
            auto type=resolve(i,i+1);
            auto origin=types.find(type);
            if (origin==types.end() || origin->second.empty()) continue;
            auto close=tokens[open].mate;
            if (at(open+1)=="{") continue; // Solidity named arguments need parameter names.
            Id count=open+1==close?0:1;
            for (size_t j=open+1;j<close;j=next(j)) if (at(j)==",") ++count;
            out.use(owner,pos(i+1),at(i+1),"method:"+origin->second+":"+String(at(i+1)),count);
        }
    }
};
}
