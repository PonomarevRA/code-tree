#pragma once
#include "model.hpp"
#include <string_view>
#include <stdexcept>
#include <cstring>

namespace ct {
// Unsigned base-128 counts for mapped summaries and file directories.
inline void append_count(std::string& bytes,Id n) {
    while (n>=128) {
        bytes.push_back(char(128|(n&127)));
        n>>=7;
    }
    bytes.push_back(char(n));
}

// Length-prefixed fields in the internal cache. No unaligned reads.
struct Writer {
    std::string data;
    void number(Id value) { data.append(reinterpret_cast<const char*>(&value),4); }
    void text(std::string_view value) {
        if (value.size()>=UINT32_MAX) throw std::length_error("fact too large");
        number(Id(value.size()));
        data.append(value);
    }
};
struct Reader {
    std::string_view data;
    std::string_view take(size_t count) {
        if (count>data.size()) throw std::runtime_error("short fact");
        auto field=data.substr(0,count);
        data.remove_prefix(count);
        return field;
    }
    Id number() {
        Id n;
        std::memcpy(&n,take(4).data(),4);
        return n;
    }
    Id count() {
        Id n=0;
        for (unsigned shift=0;shift<32;shift+=7) {
            Id next=static_cast<unsigned char>(take(1)[0]);
            if (shift==28 && next>15) throw std::runtime_error("bad compact integer");
            n|=(next&127)<<shift;
            if (next<128) return n;
        }
        throw std::runtime_error("truncated compact integer");
    }
    std::string_view text() { return take(number()); }
    bool empty() const { return data.empty(); }
    void end() const { if (!empty()) throw std::runtime_error("trailing facts"); }
};
}
