#pragma once
#include "model.hpp"
namespace ct {
// Both kinds of evidence are anchored to the original physical source tokens.
struct Include { std::string path; Id line,column; bool system; };
struct Alias { Id line,column; std::string name; };
std::vector<Include> preprocess(File& file,const std::vector<std::string>& defines,std::vector<Alias>& aliases);
}
