#pragma once
#include "../snapshot.hpp"
#include <iosfwd>

namespace ct {
constexpr size_t maxMotifDepth=8;

// Write two reports on graph to out. Depth bounds the radius of each typed
// uses neighborhood and sets the exact number of edges in Lean proof paths.
// Limit caps examples per section. Budget bounds probes across both searches.
// Invalid bounds throw std::invalid_argument. Broken ranges or endpoints
// throw std::runtime_error before any output.
void motifs(const Snapshot& graph,size_t limit,size_t budget,std::ostream& out,size_t depth=2);
}
