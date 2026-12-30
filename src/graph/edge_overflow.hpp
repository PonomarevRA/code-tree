#pragma once
#include "range.hpp"

namespace ct::codec {
// After the string pool each edge table has one sparse directory, followed
// by the redirected pages in key order. Offsets are relative to its payload.
// The old in-line slot is a zero-filled tombstone beginning with an invalid
// codec tag. No redirect can point to another index or to an earlier snapshot.
struct EdgeRedirect {
    uint32_t page;
    uint32_t size;
    uint64_t offset;
};
static_assert(sizeof(EdgeRedirect)==16);

class EdgeOverflow {
    Range index_,payload_;
public:
    static constexpr uint8_t marker=0xff;
    size_t size() const { return index_.size()/sizeof(EdgeRedirect); }
    EdgeRedirect entry(size_t i) const { return index_.field<EdgeRedirect>(i*sizeof(EdgeRedirect)); }

    // Validate lengths and ordering before exposing the table. Do not allocate
    // from the advertised count or materialize pages from a pinned archive.
    void take(Range& body,size_t blocks,size_t limit) {
        auto count=body.take(sizeof(uint32_t)).field<uint32_t>();
        if (count>blocks) throw std::runtime_error("oversized edge redirect directory");
        index_=body.take(size_t(count)*sizeof(EdgeRedirect));
        uint64_t end=0;
        size_t next=0;
        for (size_t i=0;i<count;++i) {
            auto item=entry(i);
            if (item.page<next || item.page>=blocks || item.offset!=end ||
                !item.size || item.size%32 || item.size>limit)
                throw std::runtime_error("invalid edge redirect");
            next=item.page+1;
            end+=item.size;
        }
        payload_=body.take(end);
    }

    // Return the first redirected page at or beyond the requested index.
    size_t lower_bound(size_t page) const {
        size_t first=0,end=size();
        while (first<end) {
            auto middle=first+(end-first)/2;
            if (entry(middle).page<page) first=middle+1;
            else end=middle;
        }
        return first;
    }

    // Writers can carry forward a validated entry during a sequential merge.
    Range payload(EdgeRedirect item) const { return payload_.slice(item.offset,item.size); }

    // Resolve exactly one relocated page, never a combined physical span.
    Range page(size_t index) const {
        auto i=lower_bound(index);
        if (i==size()) throw std::runtime_error("missing edge redirect");
        auto item=entry(i);
        if (item.page!=index) throw std::runtime_error("missing edge redirect");
        return payload(item);
    }
};
}
