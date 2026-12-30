#pragma once
#include "symbol_index.hpp"
#include "context.hpp"
#include "storage/scratch.hpp"
#include <optional>

namespace ct::storage {
// Verified group boundaries. The last path restarts prefix coding on the
// next page and all offsets are relative to their respective sections.
struct FilePage {
    static constexpr size_t rows=64;
    Text last;
    uint64_t recordEnd=0,directoryEnd=0,digest=0;
    Id nodeEnd=0;
    bool projects=false;
};

// A transient, anonymous spool carries derived facts across the declaration
// and binding passes. It never retains source bytes. A parallel native scan
// owns up to one small file per worker plus the current producer frame.
struct Spool {
    Context context;
    Text records,frames,directory;
    // Borrow the normalized registry from the mapped cache. Absence is a distinct profile.
    std::optional<Text> languageManifest;
    std::vector<FilePage> pages;
    size_t selected=SIZE_MAX;
    bool partial() const { return selected!=SIZE_MAX; }
    FilePage preceding(size_t index) const { return index ? pages.at(index-1) : FilePage{}; }
    std::unique_ptr<SymbolIndex> symbols;
    std::unique_ptr<Mapping> docs,bindings;
    bool stable=false,sameFacts=false;
    // The segmented layout derives the base ordinal from the directory. The compressed
    // record carries a sentinel and survives changes to preceding files.
    bool relative=false;
    // Rolling manifest after each complete directory group, including
    // the final short group. Recomputed suffixes are transaction-local.
    std::vector<uint64_t> manifests;
    size_t decoded=0,projectSummaries=0;
    // Only a verified two-way index can reuse the two directions independently.
    bool reuseProviders=false,reuseConsumers=false;
    // Only replacements contribute old keys. The paired ordinal belongs to
    // the pinned USE2 directory, before any file additions or deletions.
    std::vector<std::pair<Id,Id>> priorProviders,priorConsumers;
    size_t consumerLookups=0,consumerCandidates=0;
    uint64_t factCheck=0;
    size_t cached_files=0;
    // Pin exactly the files validated before the first callback. A rename of
    // either path during ingestion must not substitute another revision.
    std::unique_ptr<Mapping> cache;
    std::unique_ptr<Snapshot> graph;
    struct Slice { off_t pos; size_t size; };

    // An untouched profile row borrows its original compressed bytes. Only
    // edited rows occupy the temporary facts spool.
    struct ProfileRow { Text prior; Slice fresh{}; };
    std::unique_ptr<Mapping> profileMap;
    std::map<std::string,ProfileRow> profiles;
    using RuleKey=std::tuple<std::string,std::string,std::string>;
    std::map<RuleKey,std::pair<uint64_t,uint64_t>> ruleCounts;

    // All slices use logical offsets, even across the in-memory prefix.
    Slice store(Text bytes) {
        Slice range{off_t(recordsBuffer.size()),bytes.size()};
        recordsBuffer.write(bytes);
        return range;
    }

    // Append a single stored slice without retaining its source file.
    void append(Slice range,std::string& data) {
        if (range.pos<0) throw std::runtime_error("invalid fact range");
        recordsBuffer.append(size_t(range.pos),range.size,data);
    }

    // The returned bytes remain valid independently of subsequent reads.
    std::string load(Slice range) {
        std::string data;
        append(range,data);
        return data;
    }

private:
    Scratch recordsBuffer{"facts"};
};
}
