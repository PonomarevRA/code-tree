#pragma once
#include "csharp_facts.hpp"

namespace ct::cs {
// Traverse the layout written by signatures(). The summary codec and the
// incremental comparison must agree about every field and record boundary.
template<class Transfer> void declaration_header(Transfer& wire) {
    for (Id types=wire.number();types;--types) wire.text();
    for (Id imports=wire.number();imports;--imports) wire.text();
}

// The caller reads the discriminant so it can retain individual record slices.
template<class Transfer> void declaration_body(Transfer& wire,Id id) {
    if (id==cs::type_record) {
        wire.ordinal(); // type node
        wire.text(); // qualified name
        wire.number(); // type flags
        for (Id parameters=wire.number();parameters;--parameters) wire.text();
        for (Id bases=wire.number();bases;--bases) wire.text();
        return;
    }
    if (id==UINT32_MAX) {
        wire.text(); // owner
        wire.text(); // field
        wire.text(); // type
        wire.number();
        return;
    }
    wire.ordinal(); // parent
    wire.method(id);
    wire.number(); // method flags
    wire.number(); // virtual slot flags
    wire.text(); // explicit interface
    for (Id generics=wire.number();generics;--generics) wire.text();
    for (Id parameters=wire.number();parameters;--parameters) {
        wire.text(); // name
        wire.text(); // type
        wire.number(); // parameter flags
    }
}
}
