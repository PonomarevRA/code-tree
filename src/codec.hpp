#pragma once
#include "graph/range.hpp"
#include <cstdint>
#include <string_view>
#include <string>
#include <memory>
#include <mutex>
#include <span>
#include <vector>
#include <functional>

namespace ct::codec {
using Bytes=std::string_view;
using Word=uint32_t;
constexpr size_t rows=256;
constexpr size_t page=8192;

struct Replacement { size_t index; std::string bytes; };
using Replacements=std::vector<Replacement>;

// A section starts with a directory of little-endian byte offsets including
// the final end offset. Unused string pages have identical adjacent offsets.
class Directory {
    Range section_;
    size_t blocks_=0;
    uint64_t offset(size_t i) const;
public:
    void take(Bytes& body,size_t blocks);
    void take(Range& body,size_t blocks);
    Range range(size_t index) const;
    Bytes block(size_t index) const;
    // Splice sorted replacements between untouched mapped spans.
    void splice(const Replacements& edits,const std::function<void(Bytes)>& emit) const;
};

// Encode independent blocks. Each table consists of rows of little-endian words.
std::string numbers(Bytes data,size_t width,bool padded=false);
// Append one encoded block without its directory. Used during streamed publication.
void block(std::string& out,Bytes raw,size_t width,bool padded=false);
void decode(Bytes block,size_t count,size_t width,std::span<Word> result,bool padded=false);
uint64_t generation();

// Encode arbitrary bytes in independent bounded blocks for the optional fact cache.
std::string pack_record(Bytes input);
std::string unpack_record(Bytes encoded);
// Decode exactly one frame into non-overlapping storage of the advertised size.
// On a malformed frame discard the output, which may be partially written.
void unpack_frame(Bytes encoded,std::span<char> output);

// Decode one bounded non-raw CTG string page after its shift and mode fields.
void decode_string_page(Bytes block,uint8_t mode,std::string& output);

// Keep decoded string views valid until the snapshot closes, even across threads.
// Large single strings stay mapped. Numeric rows use a separate bounded cache.
class StringPages {
    struct Entry {
        std::once_flag ready;
        uint16_t shift=0;
        Bytes view;
        std::string bytes;
    };
    Directory directory_;
    std::unique_ptr<Entry[]> entries_;
    size_t length_=0;
public:
    void take(Bytes& body,size_t length);
    void take(Range& body,size_t length);
    Bytes text(Word offset) const;
    // Re-encode only the final logical string page for a fixed-length manifest edit.
    std::string changed_tail(Word offset,Bytes replacement) const;
};
std::string strings(Bytes pool);
}
