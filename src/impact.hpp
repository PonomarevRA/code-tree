#pragma once
#include "snapshot.hpp"
#include <iosfwd>

namespace ct {
// Query an immutable graph. All keys belong to this revision. The edge budget
// includes discovery metadata, which is inspected but never followed.
struct ImpactRequest {
    std::vector<Text> files,nodes;
    size_t budget=10000;
};

// Emit one JSON record with shortest reverse distances and a witness per row.
void impact(const Snapshot&,const ImpactRequest&,std::ostream&);
}
