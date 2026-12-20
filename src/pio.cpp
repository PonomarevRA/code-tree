#include "documents.hpp"
#include "embedded.hpp"

namespace ct::embedded {
namespace {
using namespace documents;

// Read a single PIO identifier. Instruction operands and expression text
// are never used as symbol names.
Text identifier(Text& line) {
    line=trim(line);
    if (line.empty() || !extra::initial(line.front())) return {};
    size_t n=1;
    while (n<line.size() && (extra::initial(line[n]) || extra::digit(line[n]))) ++n;
    if (n>256) throw Invalid{};
    auto name=line.substr(0,n);
    line.remove_prefix(n);
    line=trim(line);
    return name;
}

// Consume only the documented jump predicates before a symbolic label.
Text destination(Text line) {
    for (Text condition:{"!osre","!x","!y","x--","y--","x!=y","pin"}) {
        if (!line.starts_with(condition) || line.size()==condition.size()) continue;
        char next=line[condition.size()];
        if (next==',' || space(next)) {
            line=trim(line.substr(condition.size()));
            if (line.starts_with(',')) line=trim(line.substr(1));
            break;
        }
    }
    auto target=identifier(line);
    if (line.empty() || line.starts_with('[') || line.starts_with("side ")) return target;
    return {};
}

// Label keys are scoped to one program and file. Skip embedded host language
// blocks rather than interpreting their strings or comments as instructions.
void collect(const File& file,Output& out) {
    Lines lines(file.text);
    Id program=missing,source=missing;
    std::string prefix;
    bool host=false,comment=false;
    while (!lines.rest.empty()) {
        Text line=trim(lines.next());
        if (host) {
            if (line.starts_with("%}")) host=false;
            continue;
        }
        if (comment) {
            auto end=line.find("*/");
            if (end==Text::npos) continue;
            comment=false;
            line=trim(line.substr(end+2));
        }
        auto cut=std::min({line.find(';'),line.find("//"),line.find("/*")});
        if (cut!=Text::npos) {
            comment=line.substr(cut).starts_with("/*") && line.find("*/",cut)==Text::npos;
            line=trim(line.substr(0,cut));
        }
        if (line.starts_with('%')) { host=line.ends_with('{'); continue; }
        if (line.starts_with(".program") && line.size()>8 && space(line[8])) {
            line.remove_prefix(8);
            auto name=identifier(line);
            if (name.empty() || !line.empty()) throw Invalid{};
            program=source=out.node(lines.location(name),name,"pio-program");
            prefix="pio:jump:"+file.path+":"+std::string(name)+":";
            continue;
        }
        if (source==missing || line.empty()) continue;
        auto op=identifier(line);
        if (op=="public") op=identifier(line);
        if (!op.empty() && line.starts_with(':')) {
            auto where=lines.location(op);
            source=out.node(where,op,"pio-label",prefix+std::string(op));
            out.define(source,prefix+std::string(op));
            out.child(program,source,where,op);
            line.remove_prefix(1);
            op=identifier(line);
        }
        if (op=="jmp") {
            auto name=destination(line);
            if (!name.empty()) out.use(source,lines.location(name),name,prefix+std::string(name));
        }
    }
    if (host || comment) throw Invalid{};
}
}

// Malformed files do not leak partial label claims to other programs.
Facts pio(const File& file) {
    try {
        symbols::Output out(file,"native-pio");
        collect(file,out);
        return out.finish();
    } catch (const symbols::Invalid&) {
        Facts result;
        result.errors=1;
        return result;
    }
}
}
