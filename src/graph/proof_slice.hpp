#pragma once
#include "../snapshot.hpp"
#include <iosfwd>

namespace ct {
// Write the recorded uses closure of target in graph to out as JSON. An empty
// target scans all declarations for single-use Lean theorems. limit caps each
// detail list. budget caps call sites in the requested traversal. On exhaustion
// local uniqueness is unknown. Missing or ambiguous selectors raise
// std::invalid_argument. Invalid forward rows raise std::runtime_error.
void proof_slice(const Snapshot& graph,Text target,size_t limit,size_t budget,std::ostream& out);
}
