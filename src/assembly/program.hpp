#pragma once
#include "syntax.hpp"

namespace ct::assembly {
// Keep views into one scan buffer until all explicit entries and branch targets
// are known. No instruction text or temporary labels enter the symbol index.
class Program {
    String text;
    const bool masm;
    bool data=false;
    size_t macros=0;
    std::vector<bool> sections;
    Names objects,targets,called;

    // Protect the temporary symbol tables even for directive-only files.
    static void remember(Names& names,View name) {
        if (!name.empty()) names.insert(name);
        if (names.size()>131072) throw Invalid{};
    }

    // Retain only control sites and scope boundaries. A jump without a
    // literal target still blocks control from flowing into the next label.
    void add(Action action,View name={}) {
        if (action==Action::none) return;
        if ((action==Action::call || action==Action::conditional) && name.empty()) return;
        if (sites.size()>=262144) throw Invalid{};
        sites.push_back({action,name});
        if (action==Action::call) remember(called,name);
        if (action==Action::jump || action==Action::conditional) remember(targets,name);
    }

    // Mach-O __TEXT also holds non-code constants. ELF compilers commonly
    // emit .text.<name> and NASM permits a quoted section name.
    static bool code_section(View line) {
        if (line.starts_with('"')) line.remove_prefix(1);
        auto segment=opcode(take(line));
        if (segment=="__text" && line.starts_with(',')) {
            line.remove_prefix(1);
            return take(line)=="__text";
        }
        return segment==".text" || segment.starts_with(".text.") || segment.starts_with(".text$") ||
               segment=="text" || segment==".init" || segment==".fini";
    }

    // Section switches close the preceding owner. A pushed constant pool can
    // instead return to the very same function after .popsection.
    bool section(View op,View second,View line) {
        if (op==".pushsection") {
            if (sections.size()>=128) throw Invalid{};
            sections.push_back(data);
            data=!code_section(line);
            if (!data) add(Action::end);
            return true;
        }
        if (op==".popsection" && !sections.empty()) {
            if (!data) add(Action::end);
            data=sections.back();
            sections.pop_back();
            return true;
        }
        if (op==".section" || op=="section" || op=="segment") data=!code_section(line);
        else if (second=="segment") data=op!="code" && op!="_text";
        else if (op==".text" || op==".code") data=false;
        else if (op==".data" || op==".data?" || op==".bss" || op==".rodata" || op==".const") data=true;
        else return false;
        add(Action::end);
        return true;
    }

    // Only explicit exports participate in cross-file resolution. Object
    // declarations can appear in an executable section but are never entries.
    bool declaration(View op,View line) {
        if (op==".global" || op==".globl" || op=="global" || op=="public" || op==".weak") {
            while (!line.empty()) {
                auto label=take(line);
                if (label.empty()) break;
                remember(globals,label);
                if (!line.starts_with(',')) break;
                line.remove_prefix(1);
            }
        } else if (op==".type") {
            auto name=take(line);
            if (line.starts_with(',')) line=trim(line.substr(1));
            if (line.starts_with('@') || line.starts_with('%') || line.starts_with('#')) line.remove_prefix(1);
            auto type=opcode(take(line));
            if (type=="function") remember(functions,name);
            if (type=="object" || type=="tls_object") remember(objects,name);
        } else if (op==".func" || op==".ent" || op==".seh_proc" || op==".thumb_func") {
            remember(functions,take(line));
        } else return false;
        return true;
    }

    // Macro bodies are not executed at declaration time. The same delimiters
    // can enclose further macro definitions in preprocessed listings.
    bool macro(View op,View second) {
        if (op==".macro" || op=="macro" || op=="imacro" || (second=="macro" && !macros)) {
            ++macros;
            return true;
        }
        if (op==".endm" || op=="endm" || op=="endmacro") {
            if (macros) --macros;
            return true;
        }
        return false;
    }

    // MASM procedure declarations double as entry labels and end at ENDP.
    void boundary(View first,View op,View second,View rest) {
        if (op==".size" || op==".cfi_endproc" || op==".seh_endproc" || op==".endfunc" ||
            op==".end" || second=="endp") {
            add(Action::end);
        } else if (op==".cfi_startproc") {
            add(Action::begin);
        } else if (second=="proc") {
            remember(defined,first);
            remember(functions,first);
            if (opcode(take(rest))!="private") remember(globals,first);
            add(Action::label,first);
        }
    }

    // A GAS symbol can spell a MASM keyword. Give an instruction or export
    // with an operand (e.g. "call proc") precedence over a MASM declaration.
    void statement(View first,View op,View line,bool preprocessor) {
        if (!macros && !preprocessor && declaration(op,line)) return;
        auto site=instruction(op,line);
        if (site.action!=Action::none) {
            if (!macros && !preprocessor && !data) add(site.action,site.target);
            return;
        }
        auto rest=line;
        // In GAS, "leaq macro(%rip), %rax" and "push proc" have ordinary
        // operands. Only MASM-style files admit name-first declarations.
        String second;
        if (masm) {
            auto keyword=take(rest);
            if (rest.empty() || space(line[keyword.size()])) second=opcode(keyword);
        }
        if (macro(op,second) || macros || preprocessor) return;
        if (section(op,second,line) || data) return;
        boundary(first,op,second,rest);
    }

    // Consume label chains before the instruction. Names in data sections
    // shadow exports, but cannot own calls or receive direct branches.
    void read(View line) {
        bool preprocessor=line.starts_with('%');
        if (preprocessor) line.remove_prefix(1);
        auto first=take(line);
        if (first.empty()) return;
        if (!line.starts_with(':')) return statement(first,opcode(first),line,preprocessor);
        if (macros || preprocessor) return;
        if (data) {
            remember(defined,first);
            return;
        }
        while (line.starts_with(':') && !first.empty()) {
            remember(defined,first);
            add(Action::label,first);
            line.remove_prefix(1);
            first=take(line);
        }
        if (!first.empty()) statement(first,opcode(first),line,false);
    }

public:
    Names globals,functions,defined;
    std::vector<Transfer> sites;

    // Use a private buffer only while parsing. The original bytes still
    // determine UTF-16 columns, including non-ASCII text inside a comment.
    explicit Program(const File& file):text(file.text),
        masm(file.path.ends_with(".asm") || file.path.ends_with(".ASM") || file.path.ends_with(".masm")) {
        Lines lines(text);
        Comments comments(file.path.ends_with(".s") || file.path.ends_with(".S"));
        while (!lines.rest.empty()) {
            auto source=lines.next();
            auto offset=source.data()-text.data();
            read(comments.code(source,text.data()+offset));
        }
        if (comments.open() || macros) throw Invalid{};
    }

    // Convert a view into the private scan buffer to a span in the source.
    Pos position(Lines& positions,View original,View symbol) const {
        return positions.location(original.substr(symbol.data()-text.data(),symbol.size()));
    }

    bool object(View name) const { return objects.contains(name); }

    // Explicit function metadata wins. In bare source an ordinary label is a
    // potential entry unless it is used as a branch target in the same file.
    bool entry(View name,bool owner,bool locked) const {
        if (functions.contains(name) || globals.contains(name)) return true;
        if (name.starts_with('.') || name.starts_with("LBB") || name.starts_with("Ltmp") ||
            name.starts_with("Lfunc_") || name.starts_with("$LN") || name=="@@" || decimal(name)) return false;
        return !owner || (!locked && (!targets.contains(name) || called.contains(name)));
    }
};
}
