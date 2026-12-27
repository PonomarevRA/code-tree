#pragma once
#include "proof/returns.hpp"

namespace ct::documents::proof {

// A local theorem may give the type of a witness introduced by
// "filter_upwards [theorem args, ...] with x ⟨w, ...⟩ ...". Keep only
// the first premise and its first component, both in the same scope.
class FilterWitnesses {
    struct Fact { View type; String scope; };
    std::unordered_map<Id,Fact> facts;
    View pending;
    bool awaiting_result=false;
    Id proof_indent=0;

    // Match the outer conclusion, never an existential under an implication
    // or inside the proof. The lexer splits ∀ᶠ into two notation tokens.
    static View witness(const Row& row,size_t at) {
        if (row.text(at)!="∀" || row.text(at+1)!="ᶠ" || !lean_identifier(row.text(at+2))) return {};
        size_t i=at+3;
        if (row.text(i)==":" && lean_identifier(row.text(i+1))) i+=2;
        if (row.text(i)!="in" || !lean_identifier(row.text(i+1)) || row.text(i+2)!="," ||
            row.text(i+3)!="∃" || !lean_identifier(row.text(i+4)) || row.text(i+5)!=":") return {};
        size_t end=i+6;
        while (end<row.size() && row.text(end)!=",") ++end;
        if (end==row.size()) return {};
        auto type=Signature(row,i+6).application(i+6,end,true);
        if (type.substr(0,type.find('.'))==row.text(at+2)) return {};
        return type;
    }

public:
    // A pending continuation or tactic never crosses a declaration.
    void reset() {
        awaiting_result=false;
        pending={};
        proof_indent=0;
    }

    // Limit capture to the outer proof block. A nested tactic cannot
    // introduce a witness into the enclosing proof.
    void begin_row(const Row& row,bool proof) {
        if (proof && !proof_indent) proof_indent=row.front().pos.column;
    }

    // A declaration's first result token can start on the next line.
    // Callers retain the environment only for a successful match.
    View result(const Row& row,size_t at,bool after_colon) {
        if (!after_colon && !awaiting_result) return {};
        awaiting_result=at==row.size();
        return awaiting_result ? View{} : witness(row,at);
    }

    // Keep the declared type only while the consumer has the same environment.
    void remember(Id owner,View type,const String& scope) {
        facts.emplace(owner,Fact{type,scope});
    }

    // Accept only an ordinary named theorem applied to simple arguments.
    // Later list items cannot provide the type of the first tuple pattern.
    void premise(const Row& row,Id owner,const String& scope) {
        pending={};
        if (!outer(row) || row.text(1)!="[") return;
        auto it=facts.find(owner);
        if (it==facts.end() || it->second.scope!=scope) return;
        size_t end=3;
        while (end<row.size() && lean_identifier(row.text(end))) ++end;
        if (row.text(end)=="," || row.text(end)=="]") pending=it->second.type;
    }

    // Only 'with' immediately following the premise list can consume it.
    View consume(const Row& row,size_t at) {
        auto type=pending;
        pending={};
        if (row.text(at)!="with" || !lean_identifier(row.text(at+1)) ||
            row.text(at+2)!="⟨" || !lean_identifier(row.text(at+3)) ||
            row.text(at+4)!=",") return {};
        return type;
    }

    bool outer(const Row& row) const { return row.front().pos.column==proof_indent; }
    bool active() const { return !pending.empty(); }
};
}
