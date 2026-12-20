#pragma once
#include "model.hpp"
#include "profile_data.hpp"

namespace ct::profile {
// Extract file-local observations. The caller aggregates across matching
// files and applies the evidence threshold for weak declaration shapes.
Evidence scan(const File& file);
}
