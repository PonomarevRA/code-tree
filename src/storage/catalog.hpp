#pragma once
#include "fact_store.hpp"

namespace ct::storage {
// Absorb small compressed length changes at the next group boundary. This
// spends at most 32 extra bytes per file on average across complete groups.
struct FactGroups {
    static constexpr size_t alignment=2048;
    size_t count=0,bytes=0;

    // Count both the record length word and payload, excluding the footer.
    size_t advance(size_t length) {
        bytes+=sizeof(Id)+length;
        if (++count%FilePage::rows) return 0;
        size_t fill=(alignment-bytes%alignment)%alignment;
        bytes=0;
        return fill;
    }
};

}

namespace ct::storage::catalog {
constexpr uint64_t seed=14695981039346656037ULL;

// The table root covers the header, every leaf digest and every seek key.
inline void append(Writer& table,const FilePage& page) {
    table.text(page.last);
    for (uint64_t n:{page.recordEnd,page.directoryEnd,page.digest}) {
        table.number(Id(n));
        table.number(Id(n>>32));
    }
    table.number(page.nodeEnd);
    table.number(page.projects);
}

// Decode unaligned offsets with the same bounded reader as the fact frames.
inline uint64_t wide(Reader& reader) {
    uint64_t low=reader.number();
    return low|(uint64_t(reader.number())<<32);
}

// Split the table from the preceding record area and bound each restart point.
// Never reserve memory from a count supplied by the input mapping.
inline uint64_t read(Spool& spool,uint64_t header) {
    auto bytes=spool.records;
    if (bytes.size()<12) throw std::runtime_error("short page table");
    Reader tail{bytes.substr(bytes.size()-8)};
    auto size=wide(tail);
    if (size>bytes.size()-8) throw std::runtime_error("oversized page table");
    spool.records=bytes.substr(0,bytes.size()-8-size);
    auto table=bytes.substr(spool.records.size(),size);
    Reader input{table};
    Id count=input.number();
    FilePage prior;
    for (size_t i=0;i<count;i+=FilePage::rows) {
        FilePage page;
        page.last=input.text();
        page.recordEnd=wide(input);
        page.directoryEnd=wide(input);
        page.digest=wide(input);
        page.nodeEnd=input.number();
        Id projects=input.number();
        if (projects>1 || page.last.size()>4096 || page.last<=prior.last ||
            page.recordEnd<=prior.recordEnd || page.recordEnd>spool.records.size() ||
            page.directoryEnd<=prior.directoryEnd || page.nodeEnd<prior.nodeEnd)
            throw std::runtime_error("invalid file page");
        if (spool.relative) spool.manifests.push_back(wide(input));
        page.projects=projects;
        spool.pages.push_back(page);
        prior=page;
    }
    input.end();
    if (prior.recordEnd!=spool.records.size() || prior.nodeEnd!=spool.graph->size())
        throw std::runtime_error("incomplete page table");
    spool.cached_files=count;
    return hash(table,header);
}

// SymbolWriter encodes a four-byte prefix/suffix pair and compact lengths.
// Predict its cursor without allocating or serializing any declaration bytes.
inline size_t width(uint64_t n) {
    size_t size=1;
    while (n>=128) { ++size; n>>=7; }
    return size;
}

inline size_t directory_bytes(Text path,Text prior,const Unit& unit) {
    size_t prefix=0;
    while (prefix<std::min(path.size(),prior.size()) && path[prefix]==prior[prefix]) ++prefix;
    auto summary=unit.summary.size ? unit.summary.size : unit.priorSummary.size();
    return 4+path.size()-prefix+16+1+(unit.config?8:0)+width(unit.count)+width(unit.errors)
        +width(summary)+summary+width(unit.comments.size+unit.priorComments.size());
}
}
