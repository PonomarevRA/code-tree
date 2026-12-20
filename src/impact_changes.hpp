#pragma once
#include "snapshot.hpp"

namespace ct {
// Return sorted, unique source paths added, removed or changed in content or
// project configuration. Both inputs must be compatible native --incremental
// directories or archives. Throws on invalid indexes or incompatible options.
// A binding-only change in an untouched consumer is outside this comparison.
std::vector<std::string> changed_files(const fs::path& before,const fs::path& after,size_t cacheBytes);
}
