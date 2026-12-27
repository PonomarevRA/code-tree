#pragma once
#include "facts.hpp"
#include "projects.hpp"
#include <unordered_map>
#include <unordered_set>

namespace ct {
// Both TS passes tokenize the same immutable buffer. Token offsets and
// borrowed local names are only valid during this file's semantic scan.
struct ScriptArrows {
    struct Body {
        Id caller;
        size_t begin,end;
        std::unordered_set<std::string_view> shadows;
    };
    std::unordered_map<size_t,Body> by_arrow;
};

// Type and field facts augment method nodes after ordinary syntax extraction.
void scan_objects(const File& file,Facts& facts,const Project& config,Methods* methods,
                  const ScriptArrows& arrows);
std::unique_ptr<Resolver> object_resolver();
}
