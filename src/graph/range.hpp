#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <functional>
#include <stdexcept>
#include <string>
#include <string_view>

namespace ct::codec {
// A borrowed section of either a mapped file or a pinned archive artifact.
// The owner keeps the reader alive. Subsections never retain scratch buffers.
class Range {
public:
    using Read=std::function<void(uint64_t,char*,size_t)>;
    using View=std::string_view;
private:
    const Read* read=nullptr;
    const char* data=nullptr;
    size_t start=0,length=0;
public:
    Range()=default;
    Range(View bytes):data(bytes.data()),length(bytes.size()) {}
    Range(const Read& reader,size_t size):read(&reader),length(size) {}
    bool direct() const { return !read; }
    size_t size() const { return length; }
    bool empty() const { return !length; }

    // Reject oversized subranges before computing absolute file offsets.
    Range slice(size_t pos,size_t count) const {
        if (pos>length || count>length-pos) throw std::runtime_error("invalid graph range");
        Range result=*this;
        result.start+=pos;
        result.length=count;
        return result;
    }
    Range drop(size_t count) const { return slice(count,length-count); }
    Range take(size_t count) {
        auto part=slice(0,count);
        *this=drop(count);
        return part;
    }
    View mapped() const {
        if (read) throw std::logic_error("archive range needs a reader");
        return length?View(data+start,length):View{};
    }
    void copy(void* dest) const {
        if (!length) return;
        if (read) (*read)(start,static_cast<char*>(dest),length);
        else std::memcpy(dest,data+start,length);
    }
    template<class T> T field(size_t pos=0) const {
        T value;
        slice(pos,sizeof(T)).copy(&value);
        return value;
    }

    // The caller supplies reusable storage only for the indirect path.
    View load(std::string& scratch,size_t limit) const {
        if (length>limit) throw std::runtime_error("oversized graph block");
        if (!read) return mapped();
        scratch.resize(length);
        copy(scratch.data());
        return scratch;
    }
    // Mapping-backed encoders can forward one span. Archive reads, checksums
    // and copies advance in bounded windows, even for an unchanged graph.
    template<class Emit> void visit(Emit emit) const {
        if (!read) { emit(mapped()); return; }
        std::array<char,16384> buffer;
        for (size_t offset=0;offset<length;) {
            auto size=std::min(buffer.size(),length-offset);
            (*read)(start+offset,buffer.data(),size);
            emit(View(buffer.data(),size));
            offset+=size;
        }
    }
};
}
