#pragma once
#include "../include/code_tree.h"
#include <stdexcept>
#include <string_view>

namespace ct {
// Both front ends use one strict allow-list. A misspelling must not silently
// select a different analysis for the lifetime of an incremental index.
inline uint32_t structure_flags(std::string_view option,bool& supplied) {
    if (supplied) throw std::invalid_argument("specify --structure only once");
    supplied=true;
    if (option=="--structure" || option=="--structure=all") return CT_BLOCK_ALL;
    if (option=="--structure=none") return 0;
    option.remove_prefix(std::string_view("--structure=").size());
    uint32_t blocks=0;
    while (true) {
        auto comma=option.find(',');
        auto name=option.substr(0,comma);
        uint32_t bit;
        if (name=="generics") bit=CT_BLOCK_GENERICS;
        else if (name=="branches") bit=CT_BLOCK_BRANCHES;
        else if (name=="loops") bit=CT_BLOCK_LOOPS;
        else if (name=="lambdas") bit=CT_BLOCK_LAMBDAS;
        else throw std::invalid_argument("expected all, none or a list of generics,branches,loops,lambdas");
        if (blocks & bit) throw std::invalid_argument("duplicate structure block");
        blocks|=bit;
        if (comma==std::string_view::npos) return blocks;
        option.remove_prefix(comma+1);
    }
}
}
