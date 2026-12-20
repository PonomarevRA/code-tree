#pragma once
#include "structure.hpp"
#include <map>

namespace ct::structure {
// Collect direct transfers in lexical order. Scopes are local to one file
// and independent of the optional visibility of branches or closures.
class Jumps {
    struct Site {
        Id parent;
        Point point;
        Id step;
    };
    struct Label {
        Site site{};
        Id id=module;
        bool defined=false,duplicate=false;
        size_t begin=0,end=Text::npos;
    };
    using Key=std::pair<size_t,std::string>;
    using Table=std::map<Key,Label>;
    struct Transfer {
        Site site;
        Table::iterator target;
        size_t token;
        Id id=module;
    };
    struct Step { Id next=module,alternate=module; };
    Tree& tree;
    Table labels;
    std::vector<Transfer> transfers;
    std::unordered_map<size_t,Id> tails;
    std::vector<Step> flow;
    size_t budget=12u<<20;

    Table::iterator target(size_t scope,Text name);
    Id append(size_t scope);
    void resolve(Transfer& transfer);
    std::vector<Id> components() const;
public:
    explicit Jumps(Tree& output):tree(output) {}
    void label(size_t scope,Id parent,Point at,Text name,size_t begin=0,size_t end=Text::npos);
    void go(size_t scope,Id parent,Point at,Text name,bool conditional=false,size_t token=0);
    Id branch(size_t scope);
    void join(size_t scope,Id guard);
    void stop(size_t scope);
    void finish();
};

void basic_jumps(const File& file,Text language,Tree& tree);
}
