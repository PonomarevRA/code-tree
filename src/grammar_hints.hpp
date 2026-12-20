#pragma once
#include "facts.hpp"
#include <map>
#include <set>

namespace ct {
// Only the scanner's bounded vocabulary survives extraction. Action text,
// literals outside recognized shapes and local machine paths are excluded.
struct GrammarHints {
    struct Declaration {
        std::string rule,open,close;
        bool parameters;
        bool operator==(const Declaration&) const=default;
    };
    std::map<std::string,Declaration,std::less<>> declarations;
    std::set<std::string,std::less<>> calls;
    std::string json() const;
};

GrammarHints grammar_hints(const File& grammar);
Facts guided_scan(const File& file,const GrammarHints& hints);
}
