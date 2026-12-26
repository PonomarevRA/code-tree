#pragma once
#include "facts.hpp"
#include <map>
#include <string_view>

namespace ct::trace {
namespace {
// A call to List.Add alone is not evidence of a database operation. Only
// report a candidate when the same receiver also flushes a pending batch.
inline bool tracking_call(std::string_view name) {
    return name=="Add" || name=="AddAsync" || name=="AddRange" || name=="AddRangeAsync" ||
           name=="Update" || name=="UpdateRange" || name=="Remove" || name=="RemoveRange";
}

// Separate the possible effect of storing an entity from a method's result.
// The effect cannot prove anything about the nullability of an input.
inline Id sink(Method& method,Id result) {
    const auto& call=method.values[result];
    Value value{call.pos,call.name,Kind::sink,State::unknown,call.width};
    method.values.push_back(std::move(value));
    return Id(method.values.size()-1);
}

// Calls are in evaluation order. Pair db.Add(x) and db.Set.Add(x) with
// db.SaveChanges[Async]() in this method only. Never cross a receiver
// reassignment, a conditional arm, or an earlier flush of the same batch.
inline void persistence_candidates(Method& method) {
    using Receiver=std::pair<std::string_view,Id>;
    std::map<Receiver,std::vector<Id>> pending;
    for (Id i=0;i<method.calls.size();++i) {
        const auto& call=method.calls[i];
        if (call.receiver.empty() || call.result==none) continue;
        std::string_view receiver=call.receiver;
        auto name=std::string_view(method.values[call.result].name);
        if (receiver.starts_with("this.")) receiver.remove_prefix(5);
        if (name=="SaveChanges" || name=="SaveChangesAsync") {
            auto it=pending.find({receiver,call.receiverVersion});
            if (it==pending.end()) continue;
            if (!call.conditional) {
                auto flush=sink(method,call.result);
                for (auto index:it->second) {
                    const auto& add=method.calls[index];
                    auto tracked=sink(method,add.result);
                    method.links.push_back({add.args.front().value,tracked,"track"});
                    method.links.push_back({tracked,flush,"flush"});
                }
            }
            pending.erase(it);
        } else if (!call.conditional && tracking_call(name) &&
                   !call.args.empty() && call.args.front().value!=none &&
                   !call.args.front().byReference) {
            auto root=receiver.substr(0,receiver.find('.'));
            pending[{root,call.receiverVersion}].push_back(i);
        }
    }
}
}
}
