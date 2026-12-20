#pragma once
#include "model.hpp"

namespace ct {
// Optional, line-delimited JSON keyed by the declaration's graph coordinates.
// No source text is retained after this function returns.
std::string documentation(const File& file,const std::vector<Node>& nodes);
}
