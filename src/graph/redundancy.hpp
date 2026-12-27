#pragma once
#include "../snapshot.hpp"
#include <iosfwd>

namespace ct {
struct RedundancyRequest {
    size_t limit=20;          // Examples per category, independent of the counts.
    size_t budget=500000000;  // Second-hop candidates inspected across all sources.
};

// Write structural candidates in the pinned graph to out. Only resolved, non-self
// uses participate. Budget exhaustion makes the two-hop count a lower bound.
// Malformed forward ranges or endpoints raise std::runtime_error.
void redundancy(const Snapshot& graph,RedundancyRequest request,std::ostream& out);
}
