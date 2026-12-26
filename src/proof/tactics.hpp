#pragma once
#include "proof/tokens.hpp"

namespace ct::documents::proof {

// A tactic and a theorem can have the same spelling. Recognize a named
// syntax rule only if the leading literal, name and result category agree.
// Keep one pending declaration for indented grammar continuations.
class TacticSyntax {
    Token rule{};
    Id indent=0;
    bool exported=false;
public:
    template<class Publish>
    void observe(const Row& row,size_t at,bool visible,Publish publish) {
        if (row.front().pos.column<=indent) rule={};
        if (row.text(at)=="syntax") {
            rule={};
            if (row.text(at+1)!="(" || row.text(at+2)!="name" ||
                row.text(at+3)!=":=" || row.text(at+5)!=")" ||
                row.leading_literal.empty() || row.leading_literal!=row.text(at+4) ||
                !lean_identifier(row.leading_literal)) return;
            rule=row[at+4];
            indent=row.front().pos.column;
            exported=visible;
        }
        if (rule.name.empty() || row.size()<2 || row.text(row.size()-2)!=":") return;
        if (row.back().name=="tactic") publish(rule,exported);
        rule={};
    }
};
}
