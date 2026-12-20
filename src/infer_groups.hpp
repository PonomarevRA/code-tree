#pragma once
#include "infer_rules.hpp"

namespace ct::infer {
// Some forms resemble configuration entries in isolation. Admit these
// grammars only when the file supplies a complete, consistent group.
class GroupRules : protected Rules {
    // Require consecutive unary bindings, a terminator per expression and
    // a final result. Do not infer separate lambdas from isolated key:value.
    bool bindings(std::vector<Function>& group) {
        Id i=1;
        while (i<size && at(i)!="in") {
            if (!word(i) || control(at(i)) || at(i+1)!="=" ||
                !word(i+2) || at(i+3)!=":") return false;
            Id begin=i+4,end=begin;
            while (end<size && at(end)!=";") {
                spend();
                if (at(end)=="=" || at(end)==":") return false;
                end=next(end);
            }
            if (end>=size || end==begin) return false;
            group.push_back({i,1,begin,end,"binding",Style::bare});
            i=end+1;
        }
        return group.size()>=2 && i+1<size;
    }

    // Colon definitions are callable words with no explicit argument list.
    // Require a use of a preceding word and reject quoting or comment
    // syntax whose extent cannot be established from the tokens.
    bool postfix(std::vector<Function>& group) {
        Names defined;
        bool related=false;
        for (Id i=0;i<size;) {
            if (!head(i) || at(i)!=":" || !word(i+1) || head(i+1) ||
                tokens[i+1].pos.column<=tokens[i].pos.column+1) return false;
            Id begin=i+2,end=begin;
            while (end<size && at(end)!=";") {
                spend();
                auto s=at(end);
                if (!word(end) && s!="+" && s!="-" && s!="*" && s!="/" &&
                    (s.empty() || !digit(s.front()))) return false;
                if (defined.contains(s)) related=true;
                ++end;
            }
            if (end>=size || end==begin || !defined.insert(at(i+1)).second) return false;
            group.push_back({i+1,0,begin,end,"postfix",Style::postfix});
            i=end+1;
        }
        return related;
    }

protected:
    using Rules::Rules;

    // Keep tentative results private until all the group evidence is present.
    bool grouped(std::vector<Function>& functions) {
        std::vector<Function> group;
        if (at(0)=="let") {
            if (!bindings(group)) return false;
        } else if (at(0)==":") {
            if (!postfix(group)) return false;
        } else return false;
        functions=std::move(group);
        return true;
    }

    // A parameterized module owns a brace block. A call with a child
    // block inside it is not itself evidence of another declaration.
    bool module(Id i,Function& fn) {
        if (!boundary(i) || at(i)!="module" || !word(i+1) || at(i+2)!="(") return false;
        Id block=next(i+2);
        if (at(block)!="{") return false;
        fn={i+1,comma_count(i+2,true),block+1,tokens[block].mate,"module"};
        fn.params=i+2;
        fn.optional=optional_count(fn.params,fn.arity);
        return true;
    }
};
}
