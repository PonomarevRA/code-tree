#pragma once
#include "motifs_internal.hpp"

namespace ct::motif {
// The reverse search needs an upper bound on the remaining path length and
// the component where a suffix may still forbid a vertex. The two passes of
// Kosaraju's algorithm use explicit stacks even for very deep proof graphs.
struct ChainIndex {
    std::vector<Id> component;
    std::vector<uint8_t> height;

    // Compute finish order on reversed proof edges. A back edge to an active
    // frame makes arbitrarily long walks possible, so never prune on it.
    std::vector<Id> postorder(const Uses& reverse) {
        struct Frame { Id id,next; };
        std::vector<Frame> stack;
        std::vector<Id> order;
        for (Id root=0;root<component.size();++root) {
            if (component[root]!=unknown || reverse.row(root).empty()) continue;
            component[root]=root;
            height[root]=maxMotifDepth;
            stack.push_back({root,reverse.offsets[root]});
            while (!stack.empty()) {
                auto& frame=stack.back();
                Id id=frame.id;
                if (frame.next<reverse.offsets[id+1]) {
                    Id child=reverse.targets[frame.next++];
                    if (component[child]!=unknown) continue;
                    component[child]=child;
                    height[child]=maxMotifDepth;
                    stack.push_back({child,reverse.offsets[child]});
                    continue;
                }
                size_t longest=0;
                for (Id child:reverse.row(id))
                    longest=std::max(longest,size_t(height[child])+1);
                height[id]=uint8_t(std::min(longest,maxMotifDepth));
                order.push_back(id);
                stack.pop_back();
            }
        }
        return order;
    }

    // Label components using only the forward theorem-to-proof edges.
    // Axioms are sinks. No edge outside a component can ever return to it.
    ChainIndex(const Uses& uses,const Uses& reverse)
        : component(uses.kinds.size(),unknown),height(uses.kinds.size()) {
        auto order=postorder(reverse);
        std::fill(component.begin(),component.end(),unknown);
        std::vector<Id> stack;
        while (!order.empty()) {
            Id root=order.back();
            order.pop_back();
            if (component[root]!=unknown) continue;
            component[root]=root;
            stack.push_back(root);
            while (!stack.empty()) {
                Id id=stack.back();
                stack.pop_back();
                if (uses.kinds[id]!=theorem) continue;
                for (Id child:uses.row(id)) {
                    if (component[child]!=unknown || uses.kinds[child]!=theorem) continue;
                    component[child]=root;
                    stack.push_back(child);
                }
            }
        }
    }
};
}
