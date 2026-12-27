#pragma once
#include "embedded.hpp"
#include "../include/code_tree.h"
#include <unordered_map>

namespace ct {
void structure_tree(const File& file,std::string_view language,const std::vector<std::string>& defines,
                    Facts& facts,uint32_t blocks);
}

namespace ct::structure {
using embedded::module;
using embedded::Point;
using Text=std::string_view;
struct Token {
    Text text;
    Id line,column;
    Id mate=module;
    Point point() const { return {line,column}; }
};

// Local ordinals refer only to an existing declaration or a newly emitted
// structural node. No structural node can become a resolver candidate.
class Tree {
    const File& file;
    Facts& facts;
    const uint32_t blocks;
    embedded::Evidence edges;
    std::unordered_map<uint64_t,Id> locations;
    std::vector<Id> owners;
    size_t limit=12u<<20;
    static uint64_t key(Point p) { return (uint64_t(p.line)<<32)|p.column; }
public:
    Tree(const File& file,Facts& facts,uint32_t blocks);
    bool enabled(uint32_t group) const { return (blocks&group)!=0; }
    Id statement(Id parent,Point at,Text kind);
    Id declaration(Point p) const;
    Id callback(Point p) const;
    void attach(Id parent,Id child);
    Id add(Id parent,Point at,Text kind,Text name={});
    void transfer(Id from,Id to,Point at,Text name,Text relation);
    void finish() { edges.finish(); }
};

struct Exhausted {};
void braces(const File& file,Text language,const std::vector<std::string>& defines,Facts& facts,uint32_t blocks);
void python(const File& file,Tree& tree);
}
