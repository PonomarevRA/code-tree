#pragma once
#include "host_literals.hpp"

namespace ct::queries {
struct RegexUse {
    std::string dialect,flags;
    // Unsupported syntax at a known regex site cannot become a query.
    bool suppressed=false;
};

// Generic fragments also need trivia-aware checks for concatenation.
bool complete_literal(std::string_view text,std::string_view provider,const Literal& lit);
std::string_view regex_dialect(std::string_view provider);

// An empty dialect means there is no supported static regex use at this site.
RegexUse regex_use(std::string_view text,std::string_view provider,const Literal& lit);
}
