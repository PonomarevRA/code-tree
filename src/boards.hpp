#pragma once
#include "facts.hpp"
#include "symbols.hpp"
#include <unordered_map>

namespace ct {
// Return a board dialect for a supported basename or extension.
std::string board_provider(std::string_view path);
// Extract scoped settings and bindings from one file without loading its dependencies.
Facts scan_board(const File& file);
}

namespace ct::boards {
using namespace symbols;

// Local assignments use normal binding keys, so lexical and semantic builds
// share one conflict detector and both support incremental invalidation.
class Assignments {
    Output& out;
    const File& file;
    struct Owner { Id id; String role; };
    std::unordered_map<String,Owner> owners;
public:
    Assignments(Output& output,const File& input):out(output),file(input) {}
    void claim(Id owner,Pos site,View name,View kind,View role,Id scope=missing);
};

// Read Linux and Zephyr source without running cpp, dtc or the target SDK.
void devicetree(const File& file,Output& out);
}
