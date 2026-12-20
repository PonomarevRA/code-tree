#pragma once
#include "facts.hpp"
#include <unordered_map>

namespace ct::generated {
using View=std::string_view;

// Capture generator evidence before preprocessing can erase line directives.
// Never read paths named by the input.
std::string origin(const File& file,View language);
void record(const File& file,Facts& facts,const std::string& source);
bool grammar(View path);

// Index grammar roots and parser productions within a single semantic build.
class Index {
    struct Source {
        Id root=UINT32_MAX;
        std::unordered_map<std::string,Id> rules;
    };
    std::unordered_map<std::string,Source> sources;
    std::unordered_map<std::string,const Source*> unique;
    const Source* resolve(View file,const std::string& grammar) const;
public:
    void add(View path,Id base,const Facts& facts);
    void bind(View path,const std::string& source,const Facts& facts,Graph& graph) const;
};
}
