#pragma once
#include "flow.hpp"

namespace ct::ir {
// Procedure-local targets can precede or follow their references.
// Borrow the source names only until the enclosing region is closed.
class Labels {
    using View=symbols::View;
    using Pos=symbols::Pos;
    struct Branch { Id from; View target; Pos pos; };
    Flow flow;
    std::unordered_map<View,Id> labels;
    std::vector<Branch> branches;
    Id current;
public:
    explicit Labels(Id owner):current(flow.block(owner)) {}

    // Implicit continuation is valid for native fall-through, never for MLIR.
    void label(View name,Id node,bool continuation=false) {
        auto next=flow.block(node);
        if (continuation) flow.fallthrough(current,next);
        current=next;
        auto [where,unique]=labels.try_emplace(name,current);
        if (!unique) where->second=symbols::missing;
    }

    void jump(View target,Pos pos) {
        if (branches.size()>=524288) throw symbols::Invalid{};
        branches.push_back({current,target,pos});
    }

    // Missing and duplicate targets have no edge, including across methods.
    void finish(symbols::Output& out) {
        for (auto& branch:branches) {
            auto it=labels.find(branch.target);
            if (it!=labels.end() && it->second!=symbols::missing)
                flow.edge(branch.from,it->second,branch.pos);
        }
        flow.emit(out);
    }
};
}
