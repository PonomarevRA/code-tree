#pragma once
#include "snapshot.hpp"
#include <iosfwd>

namespace ct {
// Relation name shared by export and impact witnesses.
Text edge_relation(Text reason);
// Exact lookup shares the search output shape. One extra hit signals truncation.
void symbol_rows(const Snapshot&,const std::vector<Id>&,size_t,std::ostream&);
// Dispatch a read-only query, writing JSON incrementally for large exports.
void query(const Snapshot&, Text command, Text key, Text target, size_t limit, std::ostream&);
}
