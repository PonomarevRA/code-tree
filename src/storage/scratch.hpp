#pragma once
#include <algorithm>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/types.h>
#include <vector>

namespace ct::storage {
// Only the CLI installs an observer. Embedded callers never write diagnostics.
using ScratchObserver=void (*)(const char*,size_t,size_t,size_t) noexcept;
inline thread_local ScratchObserver scratch_observer=nullptr;

// Limit retained payload per spool. Zero forces the same I/O path as an overflow.
inline size_t scratch_limit() {
    const char* setting=std::getenv("CT_SCRATCH_BYTES");
    if (!setting) return 4u<<20;
    const char* end=setting+std::strlen(setting);
    size_t limit=0;
    auto parsed=std::from_chars(setting,end,limit);
    if (parsed.ec!=std::errc{} || parsed.ptr!=end || limit>(256u<<20))
        throw std::invalid_argument("CT_SCRATCH_BYTES must be between 0 and 268435456");
    return limit;
}

// Append-only derived records. Keep a bounded prefix in lazy pages and
// spill only the suffix. Offsets remain stable across the memory boundary.
class Scratch {
    static constexpr size_t page=64u<<10;
    const size_t limit;
    const char* name;
    std::vector<std::unique_ptr<char[]>> pages;
    std::unique_ptr<FILE,decltype(&std::fclose)> file{nullptr,std::fclose};
    size_t length=0;
    mutable size_t cursor=0,read_bytes=0;
    mutable bool reading=false;

    // The stdio position is relative to the spilled suffix. A seek before
    // changing direction flushes buffered writes, including on the first read.
    void read_tail(size_t offset,char* output,size_t count) const {
        if ((!reading || cursor!=offset) && fseeko(file.get(),off_t(offset),SEEK_SET))
            throw std::runtime_error("scratch seek failed");
        if (std::fread(output,1,count,file.get())!=count)
            throw std::runtime_error("scratch read failed");
        cursor=offset+count;
        read_bytes+=count;
        reading=true;
    }

    // Never copy or flush the resident prefix when the first overflow arrives.
    void spill(std::string_view bytes) {
        if (!file) file.reset(std::tmpfile());
        if (!file || (reading && fseeko(file.get(),off_t(spilled()),SEEK_SET)))
            throw std::runtime_error("scratch file unavailable");
        if (std::fwrite(bytes.data(),1,bytes.size(),file.get())!=bytes.size())
            throw std::runtime_error("scratch write failed");
        reading=false;
        length+=bytes.size();
    }

public:
    explicit Scratch(const char* label="calls",size_t budget=scratch_limit())
        : limit(budget),name(label) {}
    ~Scratch() {
        if (scratch_observer) scratch_observer(name,length,spilled(),read_bytes);
    }
    size_t size() const { return length; }
    size_t spilled() const { return length>limit ? length-limit : 0; }

    // Allocate pages on first use, without initializing untouched bytes.
    void write(std::string_view bytes) {
        if (bytes.size()>size_t(std::numeric_limits<off_t>::max())-length)
            throw std::length_error("scratch size overflow");
        while (!bytes.empty() && length<limit) {
            auto offset=length%page;
            if (!offset) pages.emplace_back(std::make_unique_for_overwrite<char[]>(std::min(page,limit-length)));
            auto count=std::min({bytes.size(),page-offset,limit-length});
            std::memcpy(pages.back().get()+offset,bytes.data(),count);
            length+=count;
            bytes.remove_prefix(count);
        }
        if (!bytes.empty()) spill(bytes);
    }

    // Copy precisely one requested record into a reusable destination string.
    void append(size_t pos,size_t count,std::string& output) const {
        if (pos>length || count>length-pos) throw std::runtime_error("invalid scratch range");
        if (count>output.max_size()-output.size()) throw std::length_error("scratch row too large");
        while (count && pos<limit) {
            auto n=std::min({count,page-pos%page,limit-pos});
            output.append(pages[pos/page].get()+pos%page,n);
            pos+=n;
            count-=n;
        }
        if (!count) return;
        auto start=output.size();
        output.resize(start+count);
        read_tail(pos-limit,output.data()+start,count);
    }

    // The consumer borrows each span only until it returns. Resident call
    // blocks flow directly into the encoder without a second staging copy.
    void replay(const auto& emit) const {
        size_t resident=length-spilled();
        for (const auto& chunk:pages) {
            auto count=std::min(page,resident);
            emit(std::string_view(chunk.get(),count));
            resident-=count;
        }
        if (!spilled()) return;
        auto buffer=std::make_unique_for_overwrite<char[]>(page);
        for (size_t start=0;start<spilled();start+=page) {
            auto count=std::min(page,spilled()-start);
            read_tail(start,buffer.get(),count);
            emit(std::string_view(buffer.get(),count));
        }
    }
};
}
