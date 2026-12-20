#pragma once
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>

namespace ct::encoding {
constexpr size_t max_bytes=16u<<20;

// Only an explicit signature can select a wide encoding. Guessing from NULs
// would make binary assets look like source files during directory discovery.
inline bool utf32(std::string_view bytes) {
    return bytes.starts_with(std::string_view("\xff\xfe\0\0",4)) ||
           bytes.starts_with(std::string_view("\0\0\xfe\xff",4));
}

inline bool wide(std::string_view bytes) {
    return bytes.starts_with("\xff\xfe") || bytes.starts_with("\xfe\xff") || utf32(bytes);
}

// Consume a code unit without alignment assumptions or native-endian casts.
inline uint32_t unit(std::string_view& bytes,bool little) {
    if (bytes.size()<2) throw std::invalid_argument("truncated wide code unit");
    uint32_t a=static_cast<unsigned char>(bytes[0]);
    uint32_t b=static_cast<unsigned char>(bytes[1]);
    bytes.remove_prefix(2);
    return little ? a+(b<<8) : (a<<8)+b;
}

// Decode exactly one scalar. A lone surrogate would otherwise produce an
// invalid UTF-8 sequence and shift every subsequent source coordinate.
inline uint32_t scalar(std::string_view& bytes,bool little,bool four) {
    auto high=unit(bytes,little);
    if (four) {
        auto low=unit(bytes,little);
        auto code=little ? (low<<16)|high : (high<<16)|low;
        if (code>0x10ffff || (code>=0xd800 && code<=0xdfff))
            throw std::invalid_argument("invalid UTF-32 scalar");
        return code;
    }
    if (high<0xd800 || high>0xdfff) return high;
    if (high>=0xdc00) throw std::invalid_argument("unpaired UTF-16 low surrogate");
    auto low=unit(bytes,little);
    if (low<0xdc00 || low>0xdfff) throw std::invalid_argument("unpaired UTF-16 high surrogate");
    return 0x10000+((high-0xd800)<<10)+(low-0xdc00);
}

// Write directly into a single bounded UTF-8 string. The limit applies
// separately to the incoming bytes and the expanded source seen by parsers.
inline void append(std::string& output,uint32_t code) {
    if (output.size()>max_bytes-4) {
        size_t width=1+(code>=0x80)+(code>=0x800)+(code>=0x10000);
        if (output.size()+width>max_bytes) throw std::length_error("decoded source exceeds 16 MiB");
    }
    if (code<0x80) output+=char(code);
    else {
        if (code>=0x10000) {
            output+=char(0xf0|(code>>18));
            output+=char(0x80|((code>>12)&63));
        } else if (code>=0x800) output+=char(0xe0|(code>>12));
        if (code>=0x800) output+=char(0x80|((code>>6)&63));
        else output+=char(0xc0|(code>>6));
        output+=char(0x80|(code&63));
    }
}

// Strip exactly one signature. UTF-8 keeps its current storage. The prefix
// mode is only for the shebang probe, which may split a surrogate pair.
inline void decode(std::string& text,bool prefix=false) {
    if (!wide(text)) {
        if (text.starts_with("\xef\xbb\xbf")) text.erase(0,3);
        return;
    }
    std::string_view bytes=text;
    bool little=bytes.front()==char(0xff);
    // UTF-32LE shares the first two bytes with UTF-16LE.
    bool four=utf32(bytes);
    bytes.remove_prefix(four?4:2);
    std::string result;
    result.reserve(bytes.size()/(four?4:2));
    while (!bytes.empty()) {
        if (prefix && bytes.size()<4) {
            if (four || bytes.size()<2) break;
            auto tail=bytes;
            auto last=unit(tail,little);
            if (last>=0xd800 && last<=0xdbff) break;
        }
        auto code=scalar(bytes,little,four);
        if (!code) throw std::invalid_argument("binary source");
        append(result,code);
    }
    text.swap(result);
}

// Unknown suffixes must pass the same text filter as UTF-8. Scan wide
// candidates without allocating a second converted file during discovery.
inline bool candidate(std::string_view bytes) {
    bool little=bytes.front()==char(0xff);
    // UTF-32LE shares the first two bytes with UTF-16LE.
    bool four=utf32(bytes);
    bytes.remove_prefix(four?4:2);
    while (!bytes.empty()) {
        auto ch=scalar(bytes,little,four);
        if (ch<32 && ch!='\t' && ch!='\n' && ch!='\r' && ch!='\f') return false;
    }
    return true;
}
}
