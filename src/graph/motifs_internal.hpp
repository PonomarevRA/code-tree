#pragma once
#include "motifs.hpp"
#include <algorithm>
#include <array>
#include <span>
#include <tuple>

namespace ct::motif {
using Row=std::span<const Id>;
constexpr Id theorem=0,axiom=1;

struct Uses {
    std::vector<Id> offsets{0},targets,kinds;
    size_t sites=0,self=0,unresolved=0;

    // Return the complete sorted row, including the empty final row.
    Row row(Id id) const {
        return Row(targets).subspan(offsets[id],offsets[id+1]-offsets[id]);
    }
};

struct Budget {
    size_t limit,probes=0;

    // Reaching the exact limit is allowed until a further probe is needed.
    bool take() {
        if (probes==limit) return false;
        ++probes;
        return true;
    }
};

// Keep only the highest ranking groups. Rejected samples still affect totals.
template<class Group> struct Results {
    size_t groups=0,occurrences=0;
    bool complete=true;
    std::vector<Group> examples;

    static bool better(const Group& a,const Group& b) { return a>b; }

    // Keep the lowest ranked retained sample at the top for replacement.
    void add(const Group& group,size_t limit) {
        ++groups;
        occurrences+=group.count;
        if (examples.size()==limit) {
            if (!better(group,examples.front())) return;
            std::pop_heap(examples.begin(),examples.end(),better);
            examples.pop_back();
        }
        examples.push_back(group);
        std::push_heap(examples.begin(),examples.end(),better);
    }
};

// A path stores the source and intermediates in forward order. The
// common target is held just once in the enclosing group.
using Path=std::array<Id,maxMotifDepth>;
struct ChainGroup {
    size_t count=0;
    Id target=unknown;
    Path first{unknown},second{unknown};

    // A full first path breaks equal-count ties even at depth > 2.
    auto rank() const { return std::tuple(count,unknown-target); }
    bool operator>(const ChainGroup& other) const {
        if (rank()!=other.rank()) return rank()>other.rank();
        return first<other.first;
    }
};

struct Chains : Results<ChainGroup> {
    size_t candidates=0,targets=0,scanned=0,limited=0;
    bool overflow=false;
};

// Count simple proof paths, retaining at most limit groups of witnesses.
Chains find_chains(const Uses& uses,size_t limit,size_t depth,Budget& budget);

// Emit complete retained paths with their common target and probe coverage.
void write_chains(std::ostream& out,const Snapshot& graph,const Uses& uses,Chains& chains,size_t depth);

// Emit the exported identity and source location of a graph vertex.
void write_node(std::ostream& out,const Snapshot& graph,Id id);
}
