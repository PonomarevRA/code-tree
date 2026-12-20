#pragma once
#include <cstddef>

namespace ct::syntax {
// Peel parentheses enclosing exactly one identifier. The surrounding token
// must introduce an expression, otherwise factory(name)() calls a result.
// Return the argument opener, or the original index on a non-match.
template<class Tokens>
std::size_t grouped_call(const Tokens& tokens,std::size_t name,std::size_t limit,bool returnKeyword=true) {
    if (!name || name+1>=limit || tokens[name+1].text!=")") return name;
    std::size_t left=name,right=name+1;
    while (left && right<limit && tokens[left-1].text=="(" && tokens[right].text==")") {
        --left;
        ++right;
    }
    if (name==left || right>=limit || tokens[right].text!="(") return name;
    if (left) {
        auto before=tokens[left-1].text;
        if (before!="(" && before!="{" && before!="[" && before!="," && before!=";" &&
            before!="=" && before!="=>" && before!=":" && before!="<-" &&
            !(returnKeyword && before=="return")) return name;
    }
    return right;
}
}
