#pragma once
#include "embedded.hpp"

namespace ct {
// CAD and EDA format dispatch. File content is already decoded except for .blend.
std::string design_provider(std::string_view path);
Facts scan_design(const File& file);

namespace design {
using Text=std::string_view;
using embedded::Point;
struct Invalid {};

// Hold observations until the document has passed structural validation.
// Repeated path and name storage is charged separately from the edge budget.
class Output {
    const File& file;
    std::string provider;
    Facts facts;
    embedded::Evidence evidence;
    size_t left=32u<<20,edge_budget=16u<<20;
public:
    Output(const File& src,std::string language):file(src),provider(std::move(language)),evidence(src,facts) {}
    Id node(Point site,Text name,Text kind,Text family);
    void edge(Id source,Id target,Point site,Text relation);
    Text kind(Id id) const { return facts.nodes.at(id).kind; }
    Facts finish() {
        evidence.finish();
        return std::move(facts);
    }
};

// Advance through UTF-8 text with one-based UTF-16 source coordinates.
struct Cursor {
    Text rest;
    Point at{1,1};
    char peek() const { return rest.empty() ? 0 : rest.front(); }
    void step();
    Text quoted(char delimiter);
    void space();
};

void kicad(Text text,Output& out,bool pcb);
void blender(Text text,Output& out);
}
}
