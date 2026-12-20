#pragma once
#include "infer_lex.hpp"
#include "profile_data.hpp"
#include <map>
#include <set>

namespace ct::profile::detail {
using namespace ct::symbols;

// Some syntaxes let value.method(x) call method(value, x). Test that
// hypothesis within a single file. Never publish a declaration alias, since
// another file with the same suffix may follow a different convention.
class FirstArgument {
    std::map<std::pair<View,Id>,View> signatures;
    std::set<std::pair<View,View>> members;
    std::vector<Id> candidates;
    struct Support {
        View first;
        bool repeated=false;
    };

    // A real method shadows a namesake free function even at another arity.
    bool matches(const Call& call) const {
        if (call.type.empty() || call.receiver.empty()) return false;
        if (members.contains({call.type,call.name})) return false;
        auto signature=signatures.find({call.name,call.arity+1});
        return signature!=signatures.end() && signature->second==call.type;
    }
public:
    // All views borrow the lexer's stable source. Duplicate definitions
    // invalidate the match even if one alternative has a different type.
    void observe(View name,Id arity,View type) {
        auto [slot,unique]=signatures.try_emplace({name,arity},type);
        if (!unique) slot->second={};
    }

    // A direct class member cannot teach an implicit receiver convention.
    void member(View owner,View name) { members.emplace(owner,name); }

    // Only value.member() can supply evidence. A static Type::member()
    // or a class name used in place of a value has no implicit argument.
    void candidate(Id index) { candidates.push_back(index); }

    // Mark only verified shapes after seeing every declaration, including
    // forward references. The graph resolver still prefers explicit methods.
    void classify(std::vector<Call>& calls) const {
        if (signatures.empty()) return;
        std::map<View,Support> support;
        for (auto id:candidates) {
            const auto& call=calls[id];
            if (!matches(call)) continue;
            auto& names=support[call.type];
            if (names.first.empty()) names.first=call.name;
            else if (names.first!=call.name) names.repeated=true;
        }
        for (auto id:candidates) {
            auto& call=calls[id];
            auto it=support.find(call.type);
            if (it!=support.end() && it->second.repeated && matches(call))
                call.style=firstArgumentStyle;
        }
    }
};
}
