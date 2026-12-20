#pragma once
#include "facts.hpp"
#include "modern_lexer.hpp"

namespace ct::modern {
// Borrow spans from the same native pass. Function ordinal equals node ID
// before contract evidence and other optional structural nodes are appended.
struct Function {
    Index name,open,begin,end;
    View owner;
    bool exposed=false, singleton=false;
};

void rust_contracts(const File& file,View crate,const std::vector<Token>& tokens,
                    const std::vector<Function>& functions,Facts& facts);
}
