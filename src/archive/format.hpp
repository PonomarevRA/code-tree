#pragma once
#include "archive/io.hpp"
#include "wire.hpp"
#include <bit>

namespace ct::archive {
static_assert(std::endian::native==std::endian::little);
constexpr std::array names={"graph.ctg","facts.cti","symbols.cts","bindings.ctb","docs.ndjson","profile.ctp"};
constexpr size_t minChunk=4096,maxChunk=16384,maxRefs=1u<<22;
constexpr size_t minPage=1024,maxPage=4096;

// FNV-1a is an integrity check for accidental damage. Always compare bytes
// before sharing a chunk across snapshots.
inline uint64_t digest(Text bytes) {
    uint64_t h=14695981039346656037ull;
    for (unsigned char c:bytes) h=(h^c)*1099511628211ull;
    return h;
}

// The most recent 64 bytes determine a boundary, allowing resynchronization
// after insertions. Cap long repetitive runs even when the mask never matches.
inline size_t cut(Text bytes,bool directory=false) {
    static constexpr auto gear=[] {
        std::array<uint64_t,256> table{};
        uint64_t state=0x53a43ac0caab1865ull;
        for (auto& entry:table) {
            state^=state<<13;
            state^=state>>7;
            state^=state<<17;
            entry=state;
        }
        return table;
    }();
    size_t minimum=directory ? minPage : minChunk;
    size_t end=std::min(directory ? maxPage : maxChunk,bytes.size());
    unsigned shift=directory ? 54 : 52;
    uint64_t h=0;
    for (size_t i=minimum-64;i<end;++i) {
        h=(h<<1)+gear[static_cast<uint8_t>(bytes[i])];
        if (i+1>=minimum && !(h>>shift)) return i+1;
    }
    return end;
}

struct Chunk {
    uint64_t offset,hash;
    uint16_t size,stored;
    uint32_t frameCheck;
};

// Alternating roots point to immutable manifests. The checksum covers every
// field before check. Never interpret offsets from an unverified root.
struct Root {
    char magic[8]={'C','T','A','R','C','0','0','2'};
    uint64_t generation=0,offset=0,length=0,hash=0;
    // Zero means an inline manifest. Otherwise offset addresses one flat
    // table of immutable page references, independent of earlier versions.
    uint64_t directoryBytes=0,directoryHash=0,check=0;
};
static_assert(sizeof(Root)==64 && sizeof(Chunk)==24);
constexpr uint64_t header=2*sizeof(Root);
constexpr uint64_t maxManifest=sizeof(Chunk)*maxRefs+8*names.size();

template<class T> Text bytes(const T& value) {
    return {reinterpret_cast<const char*>(&value),sizeof(value)};
}
inline uint64_t checksum(const Root& root) {
    return digest(bytes(root).substr(0,offsetof(Root,check)));
}

// A partial root write leaves the other slot intact. Once a root validates,
// damage to its manifest or data must fail instead of rolling back silently.
// The optional older slot is only checksum-checked. Validate all ranges
// independently before following any hints from it.
inline Root current(const Handle& file,uint64_t size,Root* previous=nullptr) {
    if (size<header) throw std::runtime_error("short archive header");
    Root best;
    for (uint64_t i=0;i<2;++i) {
        Root slot;
        file.read(i*sizeof(Root),reinterpret_cast<char*>(&slot),sizeof(slot));
        if (!slot.generation || slot.check!=checksum(slot)) continue;
        // A checksummed foreign root is never a torn write. Do not roll
        // back to a slot of another format or reuse it as append history.
        if (std::memcmp(slot.magic,best.magic,sizeof(slot.magic)))
            throw std::runtime_error("unsupported archive format, rebuild the snapshot");
        if ((slot.generation-1)%2!=i) throw std::runtime_error("invalid archive root slot");
        if (slot.generation>best.generation) std::swap(best,slot);
        if (previous) *previous=slot;
    }
    if (!best.generation || !best.length || best.length>maxManifest ||
        best.offset<header || best.offset>size || best.length>size-best.offset)
        throw std::runtime_error("invalid archive root");
    if (best.directoryBytes) {
        if (best.directoryBytes<=maxPage || best.directoryBytes>maxManifest ||
            best.length%sizeof(Chunk) ||
            best.length/sizeof(Chunk)>(best.directoryBytes+minPage-1)/minPage)
            throw std::runtime_error("invalid archive page count");
    }
    return best;
}

// Literal chunks have no encoded checksum. All chunks retain a logical digest.
inline void check_payload(Text data,const Chunk& ref) {
    if (data.size()!=ref.size || digest(data)!=ref.hash || (ref.size==ref.stored && ref.frameCheck))
        throw std::runtime_error("archive chunk checksum mismatch");
}

// The destination can belong to a cache slot, a caller or transient scratch.
// Check both the encoded and the expanded bytes before trusting either.
inline void expand_chunk(Text stored,const Chunk& ref,char* dst) {
    if (stored.size()!=ref.stored || Id(digest(stored))!=ref.frameCheck)
        throw std::runtime_error("archive frame checksum mismatch");
    codec::unpack_frame(stored,{dst,ref.size});
    check_payload({dst,ref.size},ref);
}

// Mapped inputs are immutable. Retain the decoding capacity across all
// chunks of a verification, publication or compaction pass.
inline Text checked_chunk(Text stored,const Chunk& ref,std::string& buffer) {
    if (ref.size==ref.stored) {
        check_payload(stored,ref);
        return stored;
    }
    buffer.resize(ref.size);
    expand_chunk(stored,ref,buffer.data());
    return buffer;
}

inline Text decode(const Handle& file,const Chunk& ref,std::string& buffer) {
    if (ref.stored==ref.size) {
        buffer.resize(ref.size);
        file.read(ref.offset,buffer.data(),buffer.size());
        check_payload(buffer,ref);
        return buffer;
    }
    // Keep encoded input separate from the reusable destination.
    std::array<char,maxChunk> frame;
    if (ref.stored>frame.size()) throw std::runtime_error("oversized archive frame");
    file.read(ref.offset,frame.data(),ref.stored);
    return checked_chunk({frame.data(),ref.stored},ref,buffer);
}

// Parse one fixed-width entry without assuming alignment. An extent can
// never refer to the live page table, even when its length would overflow.
inline Chunk read_extent(Reader& reader,uint64_t limit,size_t maximum) {
    Chunk ref;
    std::memcpy(&ref,reader.take(sizeof(ref)).data(),sizeof(ref));
    if (!ref.stored || ref.stored>ref.size || ref.size>maximum ||
        ref.offset<header || ref.offset>limit || ref.stored>limit-ref.offset)
        throw std::runtime_error("invalid archive extent");
    return ref;
}

// Always at most two levels: the root points at the manifest itself or at
// a small, complete list of its pages. Never replay earlier generations.
inline std::string read_directory(const Handle& file,const Root& root,std::vector<Chunk>* pages) {
    std::string table(root.length,'\0');
    file.read(root.offset,table.data(),table.size());
    if (digest(table)!=root.hash) throw std::runtime_error("archive manifest checksum mismatch");
    if (!root.directoryBytes) return table;
    std::string directory,buffer;
    directory.reserve(root.directoryBytes);
    Reader reader{table};
    while (!reader.empty()) {
        auto ref=read_extent(reader,root.offset,maxPage);
        if ((!reader.empty() && ref.size<minPage) || ref.size>root.directoryBytes-directory.size())
            throw std::runtime_error("invalid archive page size");
        directory.append(decode(file,ref,buffer));
        if (pages) pages->push_back(ref);
    }
    if (directory.size()!=root.directoryBytes || digest(directory)!=root.directoryHash)
        throw std::runtime_error("invalid archive page sequence");
    return directory;
}

// The directory contains only numeric file IDs and bounded extents, never
// paths. Validate each reference before any allocation or decompression.
template<class Start,class Consume>
ArchiveStats visit_refs(const Handle& file,const Root& root,Start start,Consume consume,
                   std::vector<Chunk>* pages=nullptr) {
    auto directory=read_directory(file,root,pages);
    Reader reader{directory};
    ArchiveStats stats{root.generation};
    Id previous=0;
    while (!reader.empty()) {
        Id id=reader.number(),count=reader.number();
        bool invalidOrder=stats.files ? id<=previous : (id!=0 || !count);
        if (id>=names.size() || invalidOrder ||
            count>maxRefs-stats.chunks || count>reader.data.size()/sizeof(Chunk))
            throw std::runtime_error("invalid archive directory");
        start(id,count);
        ++stats.files;
        previous=id;
        for (Id j=0;j<count;++j) {
            auto ref=read_extent(reader,root.offset,maxChunk);
            if (j+1<count && ref.size<minChunk)
                throw std::runtime_error("short non-final archive chunk");
            consume(ref);
            stats.bytes+=ref.size;
            ++stats.chunks;
        }
    }
    return stats;
}

// Full verification and unpacking deliberately read every live byte.
template<class Start,class Consume>
ArchiveStats visit(const Handle& file,const Root& root,Start start,Consume consume,
                   std::vector<Chunk>* pages=nullptr) {
    std::string buffer;
    return visit_refs(file,root,[&](Id id,Id){ start(id); },
                      [&](const Chunk& ref){ consume(ref,decode(file,ref,buffer)); },pages);
}
}
