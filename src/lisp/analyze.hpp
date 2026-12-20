#pragma once
#include "lisp/reader.hpp"
#include "profile_data.hpp"
#include <map>

namespace ct::lisp {
struct Arity { Id min,max; };
struct Analysis {
    profile::Evidence evidence;
    std::vector<Arity> arities;
    std::map<Id,std::vector<Arity>> cases;
};
Analysis analyze(const Tree& tree);
}
