#pragma once
#include "facts.hpp"
#include "projects.hpp"

namespace ct {
// Type and field facts augment method nodes after ordinary syntax extraction.
void scan_objects(const File& file,Facts& facts,const Project& config,Methods* methods=nullptr);
std::unique_ptr<Resolver> object_resolver();
}
