#pragma once
#include "snapshot.hpp"
#include <iosfwd>

namespace ct {
// Relation name shared by export and impact witnesses.
Text edge_relation(Text reason);
// Exact lookup shares the search output shape. One extra hit signals truncation.
void symbol_rows(const Snapshot&,const std::vector<Id>&,size_t,std::ostream&);

enum class PathDirection { forward, reverse, both };
enum class PathStatus { found, no_path, depth_exhausted, budget_exhausted };
struct PathRequest {
    PathDirection direction=PathDirection::forward;
    size_t depth=10000, budget=10000;
};
struct PathResult {
    PathStatus status;
    size_t examined;
    std::vector<Id> slots; // Original site ordinals in traversal order.
};

// Search the selected snapshot by node ordinal. Depth bounds the number of
// edges in the route. Budget counts resolved edges examined across all branches.
// A zero-length hit is distinct from a miss. Invalid endpoints throw invalid_argument.
PathResult shortest_path(const Snapshot&,Id start,Id goal,PathRequest request);
// Write the path as export-compatible edges with their original orientation.
void write_path(const Snapshot&,const PathResult&,std::ostream&);

// Dispatch a read-only query, writing JSON incrementally for large exports.
void query(const Snapshot&, Text command, Text key, Text target, size_t limit, std::ostream&);
}
