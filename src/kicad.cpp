#include "design.hpp"

namespace ct::design {
namespace {
// Retain only the first two arguments of relevant forms. Graphics, text and
// library symbol definitions can dwarf the connectivity of a real board.
struct Atom { Text value; Point site; bool quoted=false; };
struct Pad { Atom number{},net{}; };
struct Part { Atom reference{},library{}; std::vector<Pad> pads; };
enum class Scope { root,component,pad,ignored };

class Reader {
    Cursor cursor;
    Output& out;
    bool pcb;
    Part part;
    std::unordered_map<Text,Id> nets,libraries;

    // Borrow the atom without quotes. Escaped names retain their wire spelling.
    Atom atom() {
        cursor.space();
        if (cursor.peek()=='"') {
            auto where=cursor.at;
            ++where.column;
            return {cursor.quoted('"'),where,true};
        }
        auto initial=cursor;
        auto n=cursor.rest.find_first_of(" \n\r\t()\"");
        if (n==Text::npos || !n) throw Invalid{};
        auto text=initial.rest.substr(0,n);
        while (n--) cursor.step();
        return {text,initial.at};
    }

    // Reuse a net or library name inside this one file only.
    Id named(std::unordered_map<Text,Id>& index,Atom key,Text kind) {
        auto it=index.find(key.value);
        if (it!=index.end()) return it->second;
        Id node=out.node(key.site,key.value,kind,"kicad");
        index.emplace(key.value,node);
        return node;
    }

    // A pad is observed on a PCB. A schematic pin needs symbol geometry
    // before its electrical connection can be inferred, so do not guess it.
    void publish() {
        auto ref=part.reference;
        if (ref.value.empty()) return;
        Id component=out.node(ref.site,ref.value,"component","kicad");
        if (!part.library.value.empty()) {
            auto lib=named(libraries,part.library,pcb?"footprint":"symbol-library");
            out.edge(component,lib,part.library.site,"references");
        }
        for (auto& pad:part.pads) {
            auto number=pad.number;
            if (number.value.empty()) continue;
            if (number.value.size()>128) throw Invalid{};
            auto name=std::string(ref.value)+"."+std::string(number.value);
            Id id=out.node(number.site,name,"pad","kicad");
            out.edge(component,id,number.site,"has_pad");
            if (pad.net.value.empty()) continue;
            auto net=named(nets,pad.net,"net");
            out.edge(id,net,pad.net.site,"connects");
        }
    }

    // Only direct children of the expected scope may contribute connectivity.
    Scope enter(Scope parent,Text tag,Atom first,Atom second) {
        if (parent==Scope::root) {
            if ((pcb && tag=="footprint") || (!pcb && tag=="symbol")) {
                part=Part{};
                if (pcb) part.library=first;
                return Scope::component;
            }
            if (pcb && tag=="net" && !second.value.empty()) named(nets,second,"net");
            if (!pcb && (tag=="label" || tag=="global_label" || tag=="hierarchical_label")
                && !first.value.empty()) named(nets,first,"net");
        } else if (parent==Scope::component) {
            if ((tag=="property" && first.value=="Reference") ||
                (tag=="fp_text" && first.value=="reference")) part.reference=second;
            if (tag=="lib_id" && !pcb) part.library=first;
            if (tag=="pad" && pcb) {
                if (part.pads.size()>=65536) throw Invalid{};
                part.pads.push_back({first,{}});
                return Scope::pad;
            }
        } else if (parent==Scope::pad && tag=="net") {
            if (second.site.line) part.pads.back().net=second;
            // KiCad 10 uses the quoted net name alone, including numeric names.
            else if (first.quoted) part.pads.back().net=first;
        }
        return Scope::ignored;
    }

    // Parse parentheses with bounded depth, including ignored subtrees. Publish
    // when the part closes because its reference may come after all pads.
    void form(Scope parent,unsigned depth) {
        if (depth>=128 || cursor.peek()!='(') throw Invalid{};
        cursor.step();
        auto tag=atom().value;
        if (!depth && tag!=(pcb?"kicad_pcb":"kicad_sch")) throw Invalid{};
        Atom args[2]{};
        for (auto& arg:args) {
            cursor.space();
            if (cursor.peek()=='(' || cursor.peek()==')') break;
            arg=atom();
        }
        Scope scope=depth?enter(parent,tag,args[0],args[1]):Scope::root;
        for (;;) {
            cursor.space();
            if (cursor.peek()==')') break;
            if (cursor.peek()=='(') form(scope,depth+1);
            else atom();
        }
        cursor.step();
        if (scope==Scope::component) publish();
    }
public:
    Reader(Text input,Output& output,bool board):cursor{input},out(output),pcb(board) {}
    // A KiCad document has exactly one root expression.
    void run() {
        cursor.space();
        form(Scope::ignored,0);
        cursor.space();
        if (!cursor.rest.empty()) throw Invalid{};
    }
};
}

// Convert modern S-expression schematic and board documents to local evidence.
void kicad(Text text,Output& out,bool pcb) {
    Reader(text,out,pcb).run();
}
}
