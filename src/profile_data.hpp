#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace ct::profile {
inline constexpr char firstArgumentStyle[]="typed first argument";
// Evidence contains tokens and coordinates only. Never retain source buffers.
struct Rule {
    std::string kind,pattern;
    uint32_t support=0,conflicts=0;
};
struct Declaration {
    std::string name,owner,rule;
    uint32_t line=0,column=0,arity=0;
    bool weak=false;
    uint32_t parentLine=0,parentColumn=0;
};
struct Call {
    std::string caller,name,receiver,type,style;
    uint32_t line=0,column=0,arity=0;
    uint32_t callerLine=0,callerColumn=0;
};
struct Evidence {
    std::vector<Rule> rules;
    std::vector<Declaration> declarations;
    std::vector<Call> calls;
};
}
