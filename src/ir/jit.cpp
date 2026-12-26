#include "listings.hpp"
#include "labels.hpp"
#include "../assembly/syntax.hpp"
#include <optional>

namespace ct::ir {
namespace {
using namespace documents;
constexpr View header="; Assembly listing for method ";

// Keep the complete managed signature, including overloads and generic arguments.
// A register, helper, displacement or native address is not a method identity.
bool managed(View text) {
    auto owner=text.find(':'),args=text.find('('),end=text.rfind(')');
    if (!owner || owner==View::npos || args==View::npos || end==View::npos ||
        args<=owner+1 || end<=args || text.size()>2048) return false;
    if (end+1<text.size() && text[end+1]!=':') return false;
    auto type=text.substr(0,owner);
    if (type.starts_with('[') || type.find_first_of("*\t")!=View::npos) return false;
    // CoreCLR prints nested classes as Outer+Inner. A register plus a
    // displacement in a memory operand does not identify a managed type.
    auto nested=type.find('+');
    if (nested!=View::npos && (!nested || nested+1==type.size() ||
        assembly::is_register(type.substr(0,nested)))) return false;
    return type.find(' ')>=type.find('[') && text.find("ptr [")==View::npos;
}

// Remove only a terminal compilation marker. Signatures still distinguish
// methods in different types and preserve :this and return types.
View identity(View signature) {
    auto tier=signature.rfind(" (");
    if (tier!=View::npos && signature.ends_with(')')) {
        auto tag=signature.substr(tier+2);
        if (tag.starts_with("Tier") || tag.starts_with("Instrumented Tier") ||
            tag=="FullOpts)" || tag=="MinOpts)" || tag=="Tier-0)" || tag=="Tier-1)")
            return trim(signature.substr(0,tier));
    }
    return signature;
}

bool group(View name) {
    if (!name.starts_with("G_M") || name.size()>64) return false;
    auto split=name.find("_IG",3);
    if (split==View::npos || split==3 || split+3==name.size()) return false;
    constexpr View digits="0123456789ABCDEFabcdef";
    return name.substr(3,split-3).find_first_not_of(digits)==View::npos &&
           name.substr(split+3).find_first_not_of(digits)==View::npos;
}

// Peel optional code bytes and address fields emitted by JitDisasmWithCodeBytes.
View opcode(View& line) {
    while (!line.empty()) {
        auto token=line.substr(0,line.find_first_of(" \t"));
        line=trim(line.substr(token.size()));
        if ((token.size()!=2 && token.size()<4) || token.find_first_not_of("0123456789ABCDEFabcdef")!=View::npos)
            return token;
    }
    return {};
}

class Listing {
    Lines lines;
    Output& out;
    Id method=missing;
    std::optional<Labels> labels;
    bool continuation=false;

    // Each tier gets its own graph node and private instruction group table.
    // Shared lookup keys let the resolver surface ambiguity between versions.
    void begin(View signature) {
        finish();
        auto name=identity(signature);
        if (signature.size()>2304 || !managed(name)) return;
        auto pos=lines.location(name);
        method=out.node(pos,name,"jit_method",signature);
        out.define(method,"jit:method:"+String(name));
        labels.emplace(method);
    }

    void finish() {
        if (labels) labels->finish(out);
        labels.reset();
        continuation=false;
    }

    // Resolve the symbolic operands printed by the runtime. Never follow an
    // address or infer a target from a nearby load or an annotation comment.
    void transfer(View op,View args) {
        if (op=="call" || op=="callq" || op=="bl" || op=="jmp" || op=="b") {
            auto callee=args;
            if (args.starts_with('[') && args.ends_with(']')) callee=trim(args.substr(1,args.size()-2));
            if (managed(callee)) {
                if (op=="jmp" || op=="b") continuation=false;
                out.use(method,lines.location(callee),callee,"jit:method:"+String(callee));
                return;
            }
        }
        using assembly::Action;
        auto site=assembly::instruction(op,args);
        if ((site.action==Action::jump || site.action==Action::conditional) && group(site.target))
            labels->jump(site.target,lines.location(site.target));
        if (site.action==Action::jump || site.action==Action::stop || op=="int3")
            continuation=false;
    }

    // Skip preambles, diagnostics, data and everything outside method listings.
    void line(View text) {
        if (text.starts_with(header)) { begin(trim(text.substr(header.size()))); return; }
        if (text.starts_with("; Total bytes of code")) { finish(); return; }
        if (!labels) return;
        text=trim(text.substr(0,text.find(';')));
        auto colon=text.find(':');
        if (colon!=View::npos && group(text.substr(0,colon))) {
            auto name=text.substr(0,colon);
            auto pos=lines.location(name);
            auto node=out.node(pos,name,"basic_block");
            out.local_link(method,node,pos,"contains");
            labels->label(name,node,continuation);
            continuation=true;
            text=trim(text.substr(colon+1));
        }
        auto raw=opcode(text);
        if (raw.empty() || raw.size()>16) return;
        transfer(assembly::opcode(raw),text);
    }

public:
    Listing(const File& file,Output& output):lines(file.text),out(output) {}
    void run() {
        while (!lines.rest.empty()) line(trim(lines.next()));
        finish();
    }
};
}

void jit(const File& file,symbols::Output& out) {
    Listing(file,out).run();
}
}
