#pragma once
#include "lisp/reader.hpp"
#include <map>
#include <set>

namespace ct::lisp {
struct Import {
    String module;
    View prefix;
    std::map<View,View> aliases;
    std::set<View> hidden;
    bool only=false;
    View remote(View name) const;
};
struct Modules {
    String module;
    bool all=false;
    std::multimap<View,View> exported;
    std::vector<Import> imports;
    String resolve(View name,Output& out) const;
};
Modules modules(const Tree& tree,View path);
}
