#include "documents.hpp"
#include <unordered_set>

namespace ct::assembly {
using namespace documents;
using Names=std::unordered_set<View>;

// GAS, NASM and MASM use different directive spelling. Preserve symbol case
// while treating the instruction and directive vocabulary case-insensitively.
static String opcode(View text) {
    String result(text);
    for (char& c:result) if (c>='A' && c<='Z') c+=32;
    return result;
}

static View take(View& line) {
    line=trim(line);
    size_t i=0;
    while (i<line.size() && (word(line[i]) || line[i]=='.' || line[i]=='$' || line[i]=='?')) ++i;
    if (i>1024) throw Invalid{};
    auto result=line.substr(0,i);
    line=trim(line.substr(i));
    return result;
}

// Exclude indirect operands and zero-link jumps. The optional first JAL
// operand must designate the return register before the destination.
static View destination(View op,View line) {
    if (op!="call" && op!="callq" && op!="calll" && op!="bl" && op!="blx" && op!="jal" && op!="rcall") return {};
    auto name=take(line);
    if (op=="jal" && line.starts_with(",")) {
        if (name!="ra" && name!="x1" && name!="$ra") return {};
        line.remove_prefix(1);
        name=take(line);
    }
    if (op.starts_with("call") && (opcode(name)=="near" || opcode(name)=="far")) name=take(line);
    if (name.empty() || name.starts_with('.') || (name.front()>='0' && name.front()<='9')) return {};
    if (!line.empty() && !line.starts_with("@PLT") && !line.starts_with("@plt") && !line.starts_with("#") &&
        !line.starts_with(";") && !line.starts_with("//") && !line.starts_with("@ ")) return {};
    auto operand=opcode(name);
    static const Names registers{"rax","rbx","rcx","rdx","eax","ebx","ecx","edx","rsi","rdi","rsp","rbp","lr","sp"};
    if (registers.contains(operand) || ((operand[0]=='r' || operand[0]=='x') && operand.size()>1 &&
        operand.find_first_not_of("0123456789",1)==String::npos)) return {};
    return name;
}

class Scanner {
    const File& file;
    Names globals,defined;
    Output out;
    String local;
    // Scan twice so a local definition wins over a same-named export in
    // another file. Only explicit global labels participate in shared lookup.
    void pass(bool emit) {
        Lines lines(file.text);
        Id owner=missing;
        bool data=false,block=false,macro=false;
        while (!lines.rest.empty()) {
            auto line=trim(lines.next());
            while (block || line.starts_with("/*")) {
                auto end=line.find("*/");
                block=end==View::npos;
                if (block) { line={}; break; }
                line=trim(line.substr(end+2));
            }
            if (line.starts_with('%')) line.remove_prefix(1);
            auto first=take(line);
            if (first.empty()) continue;
            auto op=opcode(first);
            if (op==".macro" || op=="macro") macro=true;
            if (op==".endm" || op=="endmacro") { macro=false; continue; }
            if (macro) continue;
            if (op==".global" || op==".globl" || op=="global" || op=="public" || op==".weak") {
                while (!line.empty()) {
                    auto label=take(line);
                    if (label.empty()) break;
                    if (globals.size()>=131072) throw Invalid{};
                    if (!emit) globals.insert(label);
                    if (!line.starts_with(',')) break;
                    line.remove_prefix(1);
                }
                continue;
            }
            if (op==".section" || op=="section" || op=="segment") {
                // Mach-O __TEXT includes metadata and constants as well as code.
                auto segment=opcode(take(line));
                if (segment=="__text" && line.starts_with(',')) {
                    line.remove_prefix(1);
                    data=take(line)!="__text";
                } else data=!segment.starts_with(".text") && segment!="text" && segment!=".init" && segment!=".fini";
                owner=missing;
                continue;
            }
            if (op==".data" || op==".bss" || op==".rodata" || op==".text" || op==".code") {
                data=op!=".text" && op!=".code";
                owner=missing;
                continue;
            }
            if (data) continue;
            auto copy=line;
            auto second=opcode(take(copy));
            if (op==".size" || op==".cfi_endproc" || op==".endfunc" || second=="endp") {
                owner=missing;
                continue;
            }
            if (line.starts_with(':') || second=="proc") {
                // Local branch targets do not change ownership of later calls.
                bool entry=!first.starts_with('.') && !first.starts_with("LBB") &&
                    !first.starts_with("Ltmp") && !first.starts_with("Lfunc_") &&
                    !(first.front()>='0' && first.front()<='9');
                if (!emit && entry) {
                    if (defined.size()>=131072) throw Invalid{};
                    defined.insert(first);
                    if (second=="proc" && opcode(take(copy))!="private") globals.insert(first);
                }
                if (emit && entry) {
                    owner=out.node(lines.location(first),first,"function");
                    out.define(owner,local+String(first));
                    if (globals.contains(first)) out.define(owner,"asm:export:"+String(first));
                }
                if (second=="proc" || line.empty()) continue;
                line.remove_prefix(1);
                op=opcode(take(line));
            }
            if (!emit || owner==missing) continue;
            auto dest=destination(op,line);
            if (dest.empty()) continue;
            auto key=(defined.contains(dest)?local:"asm:export:")+String(dest);
            out.use(owner,lines.location(dest),dest,key);
        }
        if (block) throw Invalid{};
    }
public:
    explicit Scanner(const File& input):file(input),out(file,"native-assembly"),local("asm:file:"+file.path+":") {}
    Facts run() {
        pass(false);
        pass(true);
        return out.finish();
    }
};
}

namespace ct {
Facts scan_assembly(const File& file) {
    try { return assembly::Scanner(file).run(); }
    catch (const symbols::Invalid&) {
        Facts failed;
        failed.errors=1;
        return failed;
    }
}
}
