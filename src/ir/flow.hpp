#pragma once
#include "../symbols.hpp"

namespace ct::ir {
// One procedure, in listing order. Only explicit transfers become graph edges.
// Implicit fall-through participates in reachability but carries no call site.
class Flow {
    using Pos=symbols::Pos;
    struct Block { Id node,first=symbols::missing,reverse=symbols::missing; };
    struct Edge { Id from,to,next,reverse; Pos pos; };
    std::vector<Block> blocks;
    std::vector<Edge> edges;
    bool backwards=false;

    // Iterative depth-first search avoids recursion on long generated methods.
    std::vector<Id> finish_order() const {
        struct Frame { Id index,edge; };
        std::vector<bool> seen(blocks.size());
        std::vector<Id> order;
        std::vector<Frame> stack;
        for (Id i=0;i<blocks.size();++i) {
            if (seen[i]) continue;
            seen[i]=true;
            stack.push_back({i,blocks[i].first});
            while (!stack.empty()) {
                auto& top=stack.back();
                if (top.edge==symbols::missing) {
                    order.push_back(top.index);
                    stack.pop_back();
                    continue;
                }
                const auto& arc=edges[top.edge];
                top.edge=arc.next;
                if (seen[arc.to]) continue;
                seen[arc.to]=true;
                stack.push_back({arc.to,blocks[arc.to].first});
            }
        }
        return order;
    }

    // Assign a component on the transpose. A backward branch alone is
    // insufficient evidence for repetition when its target exits the routine.
    std::vector<Id> components() const {
        auto order=finish_order();
        std::vector<Id> group(blocks.size(),symbols::missing),pending;
        while (!order.empty()) {
            Id start=order.back();
            order.pop_back();
            if (group[start]!=symbols::missing) continue;
            pending.push_back(start);
            group[start]=start;
            while (!pending.empty()) {
                Id i=pending.back();
                pending.pop_back();
                for (Id e=blocks[i].reverse;e!=symbols::missing;e=edges[e].reverse) {
                    Id from=edges[e].from;
                    if (group[from]!=symbols::missing) continue;
                    group[from]=start;
                    pending.push_back(from);
                }
            }
        }
        return group;
    }

public:
    // A procedure may contain several internal blocks sharing a graph node.
    Id block(Id node) {
        if (blocks.size()>=131072) throw symbols::Invalid{};
        blocks.push_back({node});
        return Id(blocks.size()-1);
    }

    // Endpoints are block indices. A zero line denotes implicit continuation.
    void edge(Id from,Id to,Pos pos) {
        if (from>=blocks.size() || to>=blocks.size() || edges.size()>=524288) throw symbols::Invalid{};
        Id index=Id(edges.size());
        edges.push_back({from,to,blocks[from].first,blocks[to].reverse,pos});
        blocks[from].first=blocks[to].reverse=index;
        if (pos.line && from>=to) backwards=true;
    }
    void fallthrough(Id from,Id to) { edge(from,to,{0,0}); }

    // Repeat evidence points from the loop header to the closing block.
    void emit(symbols::Output& out) const {
        auto group=backwards?components():std::vector<Id>{};
        for (const auto& arc:edges) {
            if (!arc.pos.line) continue;
            Id from=blocks[arc.from].node,to=blocks[arc.to].node;
            out.local_link(from,to,arc.pos,"jumps_to");
            if (arc.from>=arc.to && group[arc.from]==group[arc.to])
                out.local_link(to,from,arc.pos,"may_repeat");
        }
    }
};
}
