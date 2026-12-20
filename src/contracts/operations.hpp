#pragma once
#include <string_view>

namespace ct::solidity {
// Preserve the distinction between delegation, static execution and
// an ordinary low-level invocation in both source and compiler graphs.
inline std::string_view operation(std::string_view name) {
    if (name=="delegatecall") return "delegates_to";
    if (name=="staticcall") return "staticcalls";
    if (name=="call") return "invokes";
    return {};
}
}
