#pragma once
#include "symbols.hpp"

namespace ct::symbols {
// Attribute order is arbitrary. Sample the start of each 256-byte region
// once so later backwards lookups also report UTF-16 columns.
class Locations {
    View source;
    std::vector<Pos> table;
    // Columns count UTF-16 units even after a checkpoint within a character.
    Pos advance(Pos p,size_t from,size_t to) const {
        for (size_t i=from;i<to;++i) {
            unsigned char c=source[i];
            if (c=='\n') { ++p.line; p.column=1; }
            else if ((c&192)!=128) p.column+=1+(c>=240);
        }
        return p;
    }
public:
    explicit Locations(View text):source(text) {
        table.push_back({1,1});
        for (size_t i=256;i<text.size();i+=256)
            table.push_back(advance(table.back(),i-256,i));
    }
    Pos operator()(View token) const {
        auto i=size_t(token.data()-source.data());
        if (token.empty() || i>=source.size()) throw Invalid{};
        return advance(table[i/256],i/256*256,i);
    }
};
}
