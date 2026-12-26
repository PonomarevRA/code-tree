#pragma once
#include "documents.hpp"
#include <algorithm>
#include <unordered_set>

namespace ct::assembly {
using namespace documents;
using Names=std::unordered_set<View>;

// Mnemonics and directives are case insensitive. Keep original symbol spelling.
inline String opcode(View text) {
    String result(text);
    for (char& c:result) if (c>='A' && c<='Z') c+=32;
    return result;
}

// Stop at expression operators so "call foo-4" cannot turn into a symbol call.
inline View take(View& line) {
    line=trim(line);
    size_t i=0;
    for (char c:line) {
        if ((word(c) && c!='-') || c=='.' || c=='$' || c=='?' || c=='@') ++i;
        else break;
    }
    if (i>1024) throw Invalid{};
    auto result=line.substr(0,i);
    line=trim(line.substr(i));
    return result;
}

// Require a complete number before interpreting a local direction suffix.
inline bool decimal(View name) {
    return !name.empty() && name.find_first_not_of("0123456789")==View::npos;
}

// Mask block comments in the private scan buffer without moving byte offsets.
// Quoted data and line comments cannot start a block. ARM bit tests use #N.
class Comments {
    bool block=false;
    const bool gas;

    // ARM GAS accepts @note as well as @ note. An attached @ is part of a
    // symbol or relocation. Keep ELF types and explicit MASM marker spellings.
    bool at_comment(View line,size_t i) const {
        if (i && !space(line[i-1]) && line[i-1]!=':') return false;
        auto tail=line.substr(i);
        if (tail.size()==1 || space(tail[1])) return true;
        if (!gas || tail.starts_with("@@")) return false;
        auto previous=i?line.find_last_not_of(" \t",i-1):View::npos;
        if (previous!=View::npos && line[previous]==',') return false;
        auto token=tail.substr(0,tail.find_first_of(" \t\r:;,"));
        if (previous!=View::npos && (token=="@B" || token=="@b" || token=="@F" || token=="@f")) return false;
        auto suffix=token.rfind('@');
        bool decorated=suffix>0 && decimal(token.substr(suffix+1));
        return !decorated;
    }

    // AArch64 bit numbers and the ARM spelling of .type follow a comma.
    // Elsewhere '#' starts a comment even when followed by a line number.
    static bool immediate(View line,size_t i) {
        if (!i || i+1==line.size()) return false;
        auto previous=line.find_last_not_of(" \t",i-1);
        if (previous==View::npos || line[previous]!=',') return false;
        auto value=line.substr(i+1);
        return (value.front()>='0' && value.front()<='9') || value=="function" || value=="object";
    }
public:
    explicit Comments(bool gasSyntax):gas(gasSyntax) {}

    // Replace closed comment spans with spaces so surrounding operands stay separate.
    View code(View line,char* base) {
        char quote=0;
        for (size_t i=0;i<line.size();++i) {
            auto rest=line.substr(i);
            char c=line[i];
            if (block || (!quote && rest.starts_with("/*"))) {
                auto end=rest.find("*/",block?0:2);
                block=end==View::npos;
                if (block) return trim(line.substr(0,i));
                std::fill_n(base+i,end+2,' ');
                i+=end+1;
            } else if (quote) {
                if (c=='\\') ++i;
                else if (c==quote) quote=0;
            } else if (c=='\'' || c=='"') {
                quote=c;
            } else if (c==';' || rest.starts_with("//") ||
                       (c=='@' && at_comment(line,i)) ||
                       (c=='#' && !immediate(line,i))) {
                return trim(line.substr(0,i));
            }
        }
        return trim(line);
    }
    bool open() const { return block; }
};

// Bare registers in Intel and ARM syntax have no '%' or '*' prefix.
inline bool is_register(View name) {
    static const Names names{"rax","rbx","rcx","rdx","rsi","rdi","rbp","rsp","rip",
        "eax","ebx","ecx","edx","esi","edi","ebp","esp","eip",
        "ax","bx","cx","dx","si","di","bp","sp","ip","pc","lr","fp","xzr","wzr","ra","zero"};
    auto lower=opcode(name);
    if (names.contains(lower)) return true;
    View reg=lower;
    if (reg.size()<2) return false;
    if (reg.front()=='r' && (reg.back()=='d' || reg.back()=='w' || reg.back()=='b')) reg.remove_suffix(1);
    return (reg.front()=='r' || reg.front()=='x' || reg.front()=='w') && decimal(reg.substr(1));
}

enum class Action { none,call,jump,conditional,stop,label,begin,end };
struct Transfer { Action action; View target{}; };

// Only a single symbolic operand qualifies. Numeric addresses, pointer
// syntax, relocation expressions and register-indirect targets are opaque.
inline View direct(View line,bool call) {
    auto name=take(line);
    auto modifier=opcode(name);
    if (modifier=="near" || modifier=="far" || modifier=="short") {
        name=take(line);
        if (opcode(name)=="ptr") name=take(line);
    }
    if (!line.empty() && !line.starts_with('@')) {
        if (opcode(take(line))!="wrt" || opcode(take(line))!="..plt" || !line.empty()) return {};
    }
    if (name.size()>4 && opcode(name.substr(name.size()-4))=="@plt") name.remove_suffix(4);
    if (name.empty() || name=="." || name=="$" || is_register(name)) return {};
    if (name.front()=='$' && decimal(name.substr(1))) return {};
    // Keep stdcall and C++ decorated names, but never bind ELF data relocations.
    auto at=name.rfind('@');
    if (at!=View::npos && at && !name.starts_with('?') && !decimal(name.substr(at+1))) return {};
    if (name.front()>='0' && name.front()<='9') {
        if (call || (name.back()!='f' && name.back()!='b') || !decimal(name.substr(0,name.size()-1))) return {};
    }
    return name;
}

// A zero link register suppresses the return address. jalr always takes
// a register target, even when a symbol appears in its address expression.
inline Transfer jump_and_link(View op,View line) {
    if (line.find(',')==View::npos) {
        if (op=="jalr") return {Action::none};
        return {Action::call,direct(line,true)};
    }
    auto reg=opcode(take(line));
    if (!line.starts_with(',')) return {Action::none};
    line.remove_prefix(1);
    bool discard=reg=="zero" || reg=="x0";
    if (op=="jalr") return {discard?Action::stop:Action::none};
    if (discard) return {Action::jump,direct(line,false)};
    if (reg=="ra" || reg=="x1" || reg=="$ra") return {Action::call,direct(line,true)};
    return {Action::none};
}

// ARM and RISC-V share some mnemonics (for example bne), but their
// compare-and-branch operands have different lengths. Reject partial input.
inline Transfer conditional(View line,unsigned skip) {
    for (unsigned i=0;i<skip;++i) {
        auto comma=line.find(',');
        if (comma==View::npos || trim(line.substr(0,comma)).empty()) return {Action::none};
        line=line.substr(comma+1);
    }
    return {Action::conditional,direct(line,false)};
}

// Restrict control-flow extraction to known branch and call mnemonics.
inline Transfer instruction(View op,View line) {
    static const Names calls{"call","callq","calll","bl","blx","rcall"};
    static const Names jumps{"jmp","jmpq","jmpl","j","b","b.w","rjmp","tail","c.j"};
    static const Names stops{"ret","retaa","retab","retq","retl","retn","retf","iret","eret","br","jr","bx","c.jr","ud2"};
    static const Names conditions{
        "ja","jae","jb","jbe","jc","jcxz","jecxz","jrcxz","je","jg","jge","jl","jle",
        "jna","jnae","jnb","jnbe","jnc","jne","jng","jnge","jnl","jnle","jno","jnp",
        "jns","jnz","jo","jp","jpe","jpo","js","jz","loop","loope","loopz","loopne","loopnz",
        "b.eq","b.ne","b.cs","b.hs","b.cc","b.lo","b.mi","b.pl","b.vs","b.vc","b.hi","b.ls",
        "b.ge","b.lt","b.gt","b.le","beq","bne","bcs","bhs","bcc","blo","bmi","bpl","bvs",
        "bvc","bhi","bls","bge","blt","bgt","ble"};
    static const Names compare{"beq","bne","blt","bge","bltu","bgeu","bgt","ble","bgtu","bleu","tbz","tbnz"};
    static const Names zero{"cbz","cbnz","beqz","bnez","blez","bgez","bltz","bgtz","c.beqz","c.bnez"};
    if (calls.contains(op)) return {Action::call,direct(line,true)};
    if (jumps.contains(op)) return {Action::jump,direct(line,false)};
    if (stops.contains(op)) return {Action::stop};
    if (op=="jal" || op=="jalr") return jump_and_link(op,line);
    if (compare.contains(op) && line.find(',')!=View::npos) return conditional(line,2);
    if (zero.contains(op)) return conditional(line,1);
    if (conditions.contains(op)) return conditional(line,0);
    return {Action::none};
}
}
