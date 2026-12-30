#include "symbol_index.hpp"
#include "facts.hpp"
#include "csharp_wire.hpp"

namespace ct {
namespace {
// Projection is optional. Fall back to generic compression for a declaration
// outside this bound, keeping the maximum size of graph-assisted expansion fixed.
constexpr size_t projectionLimit=64u<<20;

// Small counts and flags occupy a byte. Optional ordinals use zero for absent.
struct Compact {
    std::string data;
    void number(Id n) { append_count(data,n); }
    void text(Text value) {
        number(Id(value.size()));
        data.append(value);
    }
};

// Reject values that do not fit in 32 bits before using them as ordinals.
struct Cursor {
    Reader data;
    Id number() { return data.count(); }
    // Skip a projected method using exactly the schema used by Restore.
    Id ordinal() { return number()-1; }
    void method(Id) { number(); }
    Text text() { return data.take(number()); }
};

// Project and restore the same declaration stream, including local functions.
template<class Transfer> void declarations(Transfer& wire) {
    cs::declaration_header(wire);
    while (!wire.empty()) cs::declaration_body(wire,wire.ordinal());
}

struct Project {
    Reader input;
    const Facts& facts;
    Compact output;
    bool compatible=true;

    bool empty() const { return input.empty(); }
    Id number() {
        auto n=input.number();
        output.number(n);
        return n;
    }
    Id ordinal() {
        auto n=input.number();
        output.number(n+1);
        return n;
    }
    void text() { output.text(input.text()); }

    // Only omit bytes demonstrably present in the node. A future signature
    // spelling change can still use the generic record representation.
    void method(Id id) {
        auto owner=input.text(),name=input.text();
        const auto& node=facts.nodes.at(id);
        if (name!=node.name || !node.signature.starts_with(owner)) compatible=false;
        output.number(Id(owner.size()));
    }
};

struct Restore {
    Cursor input;
    const Snapshot& graph;
    Id base,count;
    Writer output;

    bool empty() const { return input.data.empty(); }
    Id number() {
        auto n=input.number();
        output.number(n);
        return n;
    }
    Id ordinal() {
        auto n=input.number()-1;
        output.number(n);
        return n;
    }
    void text() { output.text(input.text()); }

    // Check the file-relative reference and a cumulative expansion budget.
    // A corrupt record must not amplify a large graph string without limit.
    void method(Id id) {
        if (id>=count || uint64_t(base)+id>=graph.size()) throw std::runtime_error("bad summary method");
        auto node=graph.node(base+id);
        auto signature=graph.text(node.signature),name=graph.text(node.name);
        auto length=input.number();
        if (length>signature.size() || output.data.size()+length+name.size()+8>projectionLimit)
            throw std::runtime_error("bad summary signature");
        output.text(signature.substr(0,length));
        output.text(name);
    }
};
}

// Each record has an independent compression window. Preserve opaque module
// and typed payloads verbatim after the projected declaration field.
std::string pack_summary(const Facts& facts,Text raw) {
    if (!facts.nodes.empty() && facts.nodes.front().provider=="native-csharp" &&
        !facts.declarations.empty() && facts.declarations.size()<=projectionLimit) {
        Project projection{{facts.declarations},facts,{}};
        declarations(projection);
        if (projection.compatible) {
            Writer row;
            row.text(projection.output.data);
            row.data.append(raw.substr(sizeof(Id)+facts.declarations.size()));
            return '\1'+codec::pack_record(row.data);
        }
    }
    return '\0'+codec::pack_record(raw);
}

// Expand one selected summary. No reference to another file's summary is needed.
std::string unpack_summary(Text bytes,const Snapshot& graph,Id base,Id count,
                           const std::vector<bool>& methods) {
    Reader record{bytes};
    auto mode=record.take(1)[0];
    auto raw=codec::unpack_record(record.data);
    if (!mode) return raw;
    if (mode!=1) throw std::runtime_error("bad summary format");
    Reader row{raw};
    Restore expansion{{{row.text()}},graph,base,count,{}};
    cs::declaration_header(expansion);
    while (!expansion.empty()) {
        Id id=expansion.input.ordinal();
        if (id!=cs::type_record && id!=unknown) {
            if (id>=count || uint64_t(base)+id>=graph.size()) throw std::runtime_error("bad summary method");
            if (!methods.empty() && !methods.at(base+id)) {
                cs::declaration_body(expansion.input,id);
                continue;
            }
        }
        expansion.output.number(id);
        cs::declaration_body(expansion,id);
    }
    Writer output;
    output.text(expansion.output.data);
    output.data.append(row.data);
    return std::move(output.data);
}
}
