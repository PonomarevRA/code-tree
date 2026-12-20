#pragma once
#include "snapshot.hpp"
#include <map>

namespace ct::pipeline {
// Each insertion or deletion shifts a contiguous run of old node IDs.
// Keep the breaks, not a table of size previous->size(). Missing targets
// must still be rejected if a caller was incorrectly marked reusable.
class Ordinals {
    struct Run { Id first,limit,base; };
    std::vector<Run> runs;
public:
    // Consecutive old symbols may now sit anywhere in the new file.
    // Only merge translations that still have the same displacement.
    void append(Id first,Id base,Id count) {
        if (first==unknown) return;
        if (!count) return;
        if (!runs.empty()) {
            auto& last=runs.back();
            if (last.limit==first && last.base+(first-last.first)==base) {
                last.limit+=count;
                return;
            }
        }
        runs.push_back({first,first+count,base});
    }

    // Match the same logical fields as ct-symbol-v1. The file is fixed
    // for this pass. Pop matching rows in occurrence order so identical
    // signatures stay distinct even when other declarations move.
    template<class Missing>
    void replace(const Snapshot& graph,Text path,Id first,Id base,
                 const std::vector<Node>& nodes,Missing removed) {
        using Key=std::array<Text,4>;
        std::map<Key,std::vector<Id>> identities;
        for (Id i=Id(nodes.size());i>0;--i) {
            const auto& node=nodes[i-1];
            identities[{node.provider,node.kind,node.name,node.signature}].push_back(base+i-1);
        }
        for (Id id=first;id<graph.size();++id) {
            auto n=graph.node(id);
            if (graph.text(n.file)!=path) break;
            auto match=identities.find({graph.text(n.provider),graph.text(n.kind),
                                        graph.text(n.name),graph.text(n.signature)});
            if (match==identities.end() || match->second.empty()) {
                removed(n);
                continue;
            }
            append(id,match->second.back(),1);
            match->second.pop_back();
        }
    }

    // Gaps represent removed vertices. Do not map them to the shifted row
    // which happens to have the same numeric ID in this revision.
    Id translate(Id old) const {
        auto it=std::upper_bound(runs.begin(),runs.end(),old,
            [](Id id,const Run& run){ return id<run.first; });
        if (it==runs.begin() || old>=(--it)->limit)
            throw std::runtime_error("missing dependency key for removed target");
        return it->base+(old-it->first);
    }
};
}
