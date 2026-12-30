#pragma once
#include "stream.hpp"
#include "wire.hpp"
#include "symbols/translation.hpp"
#include <map>

namespace ct {
namespace storage { struct Unit; }
struct Facts;
// Lowercase 128-bit fingerprint of an ingested symbol. See docs/stable.md
// for the scope, duplicate ordering and collision limitations.
std::string stable_id(const Snapshot& graph,Id id);

Id find_stable(const Snapshot& graph,std::span<const Id> candidates,Text key);

// Declaration summaries are decoded independently against the pinned graph.
std::string pack_summary(const Facts& facts,Text raw);
std::string unpack_summary(Text bytes,const Snapshot& graph,Id base,Id count,
                           const std::vector<bool>& methods={});

// The sorted name permutation is independent of the fact directory. Resolve
// names from the pinned graph to avoid another on-disk copy of every string.
class SymbolIndex {
    Mapping mapped;
    friend class SymbolWriter;
    Text order,entries,footer;
    symbols::Translation translation;
    codec::Directory pages;
    uint64_t facts=0,docs=0;
    void page(size_t number,size_t count,std::span<Id> ids) const;
public:
    SymbolIndex(const fs::path& root,const Snapshot& graph);
    Text directory(uint64_t factCheck,uint64_t docCheck) const;
    static std::string path(Reader& row,Text previous);
    Text encoded() const { return mapped.view(); }
    Text ids() const { return order; }
    std::vector<Id> exact(const Snapshot& graph,Text name,size_t limit) const;
};

// Stream file summaries through the same clone-and-patch writer as the facts index.
class SymbolWriter {
    BlockWriter file;
    uint64_t checksum=0;
    std::string lastPath,footer;
    void append(Text bytes);
public:
    SymbolWriter(const fs::path& root,const fs::path& previous,const Snapshot& graph,
                 uint64_t factCheck,uint64_t docCheck,const SymbolIndex* stable,
                 const SymbolIndex* prior=nullptr,
                 const std::map<std::string,storage::Unit>* files=nullptr);
    void entry(Text row);
    void reuse(Text encodedRows,Text last);
    WriteStats finish();
};
}
