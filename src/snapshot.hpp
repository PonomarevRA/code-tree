#pragma once
#include "model.hpp"
#include "blocks.hpp"
#include "codec.hpp"
#include <array>
#include <memory>
#include <algorithm>
#include <filesystem>
#include <string_view>
#include <cstring>
#include <stdexcept>

namespace ct {
namespace fs = std::filesystem;
using Text = std::string_view;
inline constexpr Id unknown = UINT32_MAX;

// The header and logical records consist of little-endian 32-bit words.
// Compressed records have 64-bit section offsets.
// String references address the original length-prefixed pool.
struct Header {
    Id magic, version, metadata, nodes, edges, sites, bytes, meta_check, body_check;
};
struct Vertex {
    Id file, line, column, name, kind, signature, provider;
    Id first, count, reverse, incoming;
};
struct Call { Id source, target, line, column, name, reason; };
struct PositionPatch { Id id,line,column; };
struct CallerPatch { Id id,first,count; };
struct CallPatch { Id index; Edge replacement; };
struct CoordinateEdits {
    std::vector<PositionPatch> positions;
    std::vector<std::pair<Id,Id>> locations;
    std::vector<CallerPatch> callers;
};
struct PatchStats {
    WriteStats graph;
    size_t callBlocks=0,nodeBlocks=0,reverseBlocks=0,locationBlocks=0;
};

// Publish one new snapshot directory. Reject duplicate locations and dangling calls.
void publish(const fs::path& folder, const Graph& graph, Text metadata);

// Hold the read-only mapping for the lifetime of all views returned by Snapshot.
class Mapping {
    std::shared_ptr<const std::string> owner;
    const char* data_=nullptr;
    size_t size_;
public:
    explicit Mapping(const fs::path& path,bool allowEmpty=false);
    Mapping(const Mapping&) = delete;
    Mapping& operator=(const Mapping&) = delete;
    ~Mapping();
    Text view() const { return size_?Text(data_,size_):Text{}; }
};

// Ordinary snapshots use mmap. Archive graph readers retain the generation
// and borrow ranges for the lifetime of all numeric and string decoders.
class GraphFile {
    std::unique_ptr<Mapping> mapping;
    codec::Range::Read reader;
    size_t length=0;
public:
    explicit GraphFile(const fs::path& path);
    GraphFile(const GraphFile&)=delete;
    codec::Range range() const {
        return mapping?codec::Range(mapping->view()):codec::Range(reader,length);
    }
};

// Copy a record without assuming alignment or the lifetime of mapped C++ objects.
template<class T> class Table {
    static constexpr size_t rowsLimit=codec::block_limit<T>;
    codec::Directory blocks_;
    size_t count_=0;
    uint64_t serial_=0;
    bool padded_=false;

    struct Entry {
        uint64_t serial=0;
        size_t block=0;
        std::array<Id,codec::rows*sizeof(T)/sizeof(Id)> words;

        T at(size_t row) const {
            T value;
            std::memcpy(&value,words.data()+row*sizeof(T)/sizeof(Id),sizeof(T));
            return value;
        }
    };

    // Four fully associative slots per record type and thread. Direct mapping
    // would repeatedly evict the caller when a neighboring block has the same
    // low bits. Publish only complete blocks and invalidate a slot before reuse.
    const Entry& packed(size_t index) const {
        static thread_local Entry slots[4];
        static thread_local unsigned next=0;
        size_t block=index/codec::rows;
        for (const auto& item:slots)
            if (item.serial==serial_ && item.block==block) return item;
        auto& slot=slots[next++%4];
        slot.serial=0;
        size_t count=std::min(codec::rows,count_-block*codec::rows);
        // Each numeric value occupies at most five bytes before LZ coding.
        // Only the archive path needs a borrowed staging area.
        auto source=blocks_.range(block);
        static thread_local std::string scratch;
        auto bytes=source.load(scratch,rowsLimit);
        codec::decode(bytes,count,sizeof(T),slot.words,padded_);
        slot.block=block;
        slot.serial=serial_;
        return slot;
    }
public:
    bool padded() const { return padded_; }
    const codec::Directory& directory() const { return blocks_; }
    // Reuse a compressed page only when the complete new rows, final-page
    // length and codec layout agree. The returned range borrows this snapshot.
    codec::Range matching_page(size_t block,std::span<const T> rows,bool padded) const {
        const auto first=block*codec::rows;
        if (padded!=padded_ || first>=count_ ||
            rows.size()!=std::min(codec::rows,count_-first)) return {};
        if (std::memcmp(packed(first).words.data(),rows.data(),rows.size_bytes())) return {};
        return blocks_.range(block);
    }
    // Claim a complete table and advance to the next region.
    void take(codec::Range& rest, Id count,bool padded=false) {
        padded_=padded;
        count_=count;
        serial_=codec::generation();
        blocks_.take(rest,(count_+codec::rows-1)/codec::rows);
    }
    // Attach the optional index only after the ordinary tables have been read.
    void take_overflow(codec::Range& body) { blocks_.take_overflow(body,count_,rowsLimit); }
    // Copy a contiguous range while each decoded slot is still pinned by
    // this thread. Never expose the cache storage to a caller.
    void copy_rows(size_t index,std::span<T> output) const {
        if (index>count_ || output.size()>count_-index)
            throw std::runtime_error("invalid record range");
        while (!output.empty()) {
            auto row=index%codec::rows;
            auto count=std::min(output.size(),codec::rows-row);
            auto source=packed(index).words.data()+row*sizeof(T)/sizeof(Id);
            std::memcpy(output.data(),source,count*sizeof(T));
            output=output.subspan(count);
            index+=count;
        }
    }
    T operator[](size_t index) const {
        if (index >= count_) throw std::runtime_error("invalid record index");
        return packed(index).at(index%codec::rows);
    }
};

class Snapshot {
    friend struct Insertion;
    GraphFile mapping_;
    Header header_;
    Table<Vertex> nodes_;
    Table<Call> calls_;
    Table<Id> reverse_, locations_;
    Id reverseSlots_=0;
    std::shared_ptr<const struct Insertion> insertion;
    Vertex inserted_node(Id) const;
    Call inserted_call(Id) const;
    Id inserted_rank(Id) const;
    Id inserted_site(Id) const;
    codec::Range encodedPool_;
    codec::StringPages pages_;
    PatchStats rewrite(const fs::path& folder,const fs::path& previous,Text json,
                       std::array<codec::Replacements,4>& changes) const;
public:
    explicit Snapshot(const fs::path& folder);
    // Returned views expire when the mapping closes.
    Text text(Id offset) const;
    codec::Range range() const { return mapping_.range(); }
    Text encoded() const { return range().mapped(); }
    Text encoded_header() const { return {reinterpret_cast<const char*>(&header_),sizeof(header_)}; }
    Text metadata() const { return text(header_.metadata); }
    Id size() const { return header_.nodes; }
    Id edges() const { return header_.edges; }
    // The segmented layout reserves unused slots between target groups. Vertex::reverse
    // indexes physical slots, while edges() always counts live references.
    bool segmented() const;
    Id reverse_slots() const;
    bool can_replace_metadata() const;
    // A metadata-only update can still migrate physical edge groups.
    PatchStats replace_metadata(const fs::path& folder,const fs::path& previous,Text json) const;
    // The caller verifies declarations and supplies any redistributed caller
    // ranges. File totals must match. False requests a full build before output.
    bool patch_calls(const fs::path& folder,const fs::path& previous,Text json,
                     const std::vector<CallPatch>& edits,PatchStats& stats,
                     const CoordinateEdits& editsByFile={}) const;
    Id sites() const { return header_.sites; }
    const Table<Call>& call_pages() const { return calls_; }
    const Table<Id>& reverse_pages() const { return reverse_; }
    Vertex node(Id index) const { return insertion?inserted_node(index):nodes_[index]; }
    Call call(Id index) const { return insertion?inserted_call(index):calls_[index]; }
    Id location(Id index) const { return insertion?inserted_rank(index):locations_[index]; }
    Id incoming(Id index) const { return insertion?inserted_site(index):reverse_[index]; }
    // Public keys are file:line:column, stable inside this snapshot only.
    std::string key(Id index) const;
    Id find(Text key) const;
    // Check checksums, UTF-8, all endpoints and both indexes. Throws on failure.
    void verify() const;
};

// Escape an UTF-8 value for embedding in a JSON object.
std::string quote(Text value);
void check_utf8(Text value);
void build(const fs::path& root, const fs::path& folder, const std::vector<std::string>& defines);
}
