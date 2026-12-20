#include "symbol_index.hpp"
#include <map>

namespace ct {
namespace {
// Count only indistinguishable declarations. Unrelated insertions in the same
// source must not renumber a method. Ingest publishes each file contiguously
// and interns equal fields, so this scan only compares file-local pool offsets.
Id occurrence(const Snapshot& graph,Id id,const Vertex& symbol) {
    Id n=0;
    while (id) {
        auto prior=graph.node(--id);
        if (prior.file!=symbol.file) break;
        if (prior.name==symbol.name && prior.kind==symbol.kind &&
            prior.signature==symbol.signature && prior.provider==symbol.provider) ++n;
    }
    return n;
}

// Two different 64-bit recurrences give deterministic, non-cryptographic
// fingerprints. Prefix each field with its length to disambiguate boundaries.
class Fingerprint {
    uint64_t a=14695981039346656037ULL,b=5381;
    void byte(unsigned char c) {
        a=(a^c)*1099511628211ULL;
        b=b*65599+c;
    }
public:
    void number(Id value) {
        for (unsigned shift=0;shift<32;shift+=8) byte(static_cast<unsigned char>(value>>shift));
    }
    void field(Text value) {
        number(Id(value.size()));
        for (unsigned char c:value) byte(c);
    }
    std::string hex() const {
        std::string result;
        result.reserve(32);
        for (auto word:{a,b})
            for (int shift=60;shift>=0;shift-=4)
                result.push_back("0123456789abcdef"[(word>>shift)&15]);
        return result;
    }
};
}

// Versioned logical key independent of physical coordinates and graph ordinals.
// A provider's signature includes only the scope and types it can recover.
static std::string fingerprint(const Snapshot& graph,const Vertex& symbol,Id ordinal) {
    Fingerprint key;
    key.field("ct-symbol-v1");
    for (Id offset:{symbol.file,symbol.provider,symbol.kind,symbol.name,symbol.signature})
        key.field(graph.text(offset));
    key.number(ordinal);
    return key.hex();
}

std::string stable_id(const Snapshot& graph,Id id) {
    auto symbol=graph.node(id);
    return fingerprint(graph,symbol,occurrence(graph,id,symbol));
}

// All candidates have the same name and arrive in graph order. Count
// duplicates per file once instead of scanning each preceding prefix.
Id find_stable(const Snapshot& graph,std::span<const Id> candidates,Text key) {
    Id file=unknown,match=unknown;
    std::map<std::array<Id,3>,Id> occurrences;
    for (auto id:candidates) {
        auto node=graph.node(id);
        if (node.file!=file) {
            occurrences.clear();
            file=node.file;
        }
        Id ordinal=occurrences[{node.provider,node.kind,node.signature}]++;
        if (fingerprint(graph,node,ordinal)!=key) continue;
        if (match!=unknown) throw std::runtime_error("ambiguous stable ID");
        match=id;
    }
    return match;
}
}
