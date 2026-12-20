#pragma once
#include "symbols.hpp"

namespace ct {
// Native HDL providers. A malformed lexical stream publishes no partial claims.
std::string hdl_provider(std::string_view path);
Facts scan_hdl(const File& file);

namespace hdl {
using namespace symbols;

// Match VHDL names without case but retain original spelling in the graph.
// Group delimiters carry a forward index so skipping nested expressions is O(1).
struct Token {
    View text;
    Pos pos;
    Id next;
    bool name;
};
class Tokens {
    View original;
    String folded;
    std::vector<Token> items;
public:
    Tokens(View source,bool vhdl);
    Tokens(const Tokens&)=delete;
    Tokens& operator=(const Tokens&)=delete;
    size_t size() const { return items.size(); }
    View operator[](size_t i) const { return i<size()?items[i].text:View{}; }
    bool name(size_t i) const { return i<size() && items[i].name; }
    size_t next(size_t i) const { return items.at(i).next; }
    Pos at(size_t i) const { return items.at(i).pos; }
    View spelling(size_t i) const;
};

// Each instance has its own identity. Bind explicit formal ports separately
// from the unit so callers can distinguish the instance from its interface.
class Unit {
    const Tokens& t;
    Output& out;
    String scope;
    Id owner;
    struct Net { Id id; bool read=false, written=false; };
    std::unordered_map<View,Net> nets;
    String entity_scope;
    void reference(size_t name,bool write);
public:
    Unit(const Tokens& t,Output& out,size_t name,View kind,String scope);
    void implements(size_t entity);
    Id member(size_t name,View kind);
    void port(size_t name);
    void assignment(size_t lhs);
    void instance(size_t label,size_t target,size_t open,View family);
};
void vhdl(const Tokens& tokens,Output& out);
}
}
