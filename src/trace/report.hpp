#pragma once
#include "source.hpp"

namespace ct::trace {
// A context distinguishes two invocations of an identity-like function.
// Node IDs and context numbers are local to a single response.
struct Key {
    Id method,value,context=0;
    // A projection follows only one member through an object transfer.
    // Its spelling belongs to the pinned facts or the current walk.
    Text path{};
    bool after=false; // The argument's contents after a callee wrote to it.
    Id omitted=none; // Persistent list of fields superseded in a later version.
    bool operator==(const Key&) const = default;
};
struct Row {
    Key key;
    const Value* value;
    bool uncertain=false;
    bool incompleteEffects=false;
    unsigned directions=0;
    Text gap{},effectGap{}; // First missing fact in each traversal direction.
    Pos guardCall{};
    Id guardTarget=none;
    Id via=none; // First backward predecessor, used only to detect receiver recursion.
};
struct Arc {
    Id from,to;
    Text relation;
    Pos call{};
    bool backward=false;
};
struct Report {
    std::vector<Id> roots;
    std::vector<Row> nodes;
    std::vector<Arc> edges;
    size_t visited=0;
    bool exhausted=false,partial=false;
    void write(const Snapshot& graph,const Request& request,size_t parsed,std::ostream& out) const;
};
}
