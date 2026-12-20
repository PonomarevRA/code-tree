#pragma once
#include "../include/code_tree.h"
#include <ostream>
#include <string_view>

namespace ct {
// The product release, exported ABI and persistent facts evolve independently.
constexpr std::string_view index_signature=CT_INDEX_SIGNATURE;
static_assert(index_signature.size()==6 && index_signature.starts_with("CTI") &&
              index_signature.find_first_not_of("0123456789",3)==std::string_view::npos);

// CLI and local Tree-sitter builds publish the same SDK contract.
inline void print_version(std::ostream& output) {
    output << R"({"version":")" << CT_VERSION << R"(","abi":)" << CT_ABI_VERSION
           << R"(,"index":")" << index_signature << "\"}\n";
}
}
