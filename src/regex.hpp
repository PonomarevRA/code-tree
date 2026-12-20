#pragma once
#include "facts.hpp"

namespace ct::documents {
// Inspect one decoded pattern without executing it. The first node is the
// pattern root, at EOF or a synthetic coordinate for host remapping. Child
// locations count UTF-16 units. Unsupported structure yields one local error.
Facts regex_pattern(const File& expression,std::string_view dialect,
                    std::string_view flags,bool embedded);
}
