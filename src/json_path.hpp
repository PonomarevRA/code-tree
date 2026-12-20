#pragma once
#include "facts.hpp"

namespace ct::documents {
// Byte ranges in the decoded query, excluding both slash delimiters.
// Publish nested regexes only after validating the entire filter.
struct FilterPattern {
    size_t begin,end;
    std::string flags;
};

// Parse a decoded host literal. The first node is synthetic and must be
// remapped to the opening quote. Field positions refer to the decoded text.
// A malformed or unsupported query returns no nodes and one local error.
Facts json_path(const File& expression,std::vector<FilterPattern>& filters);
}
