#pragma once
#include "../fact_store.hpp"

namespace ct::storage::postings {
using Posting=std::pair<Id,Id>;

// File ordinals follow the path order of the facts index. They need no per-row length byte.
inline size_t width(size_t files) {
    if (files<=256) return 1;
    if (files<=65536) return 2;
    if (files<=16777216) return 3;
    if (files>unknown) throw std::length_error("binding file limit");
    return 4;
}

// A prefix directory is profitable only when its offsets cost less than
// the omitted high bytes. Small projects retain full-width keys.
inline size_t prefix_bytes(size_t count) {
    if (count>unknown) throw std::length_error("too many binding rows");
    if (count>262144) return 2;
    return count>1028 ? 1 : 0;
}

// Large bidirectional tables reserve at most 31 slots per high byte.
// A prefix change then moves only rows within its page, until a size
// class fills. The count on disk excludes these physically empty slots.
constexpr size_t pages=256,quantum=32;
inline bool reserve_pages(size_t count,bool dual) {
    return dual && count>=pages*quantum && count<=unknown-pages*quantum;
}

// Prefixes point to physical slots. The final prefix in each page also
// carries one byte counting trailing slots to exclude from every lookup.
struct Directory {
    size_t count,prefix,tail,stride,groups;
    Text offsets,gaps,records;
    Directory(Text payload,size_t files,bool dual) {
        Reader in{payload};
        count=in.number();
        prefix=prefix_bytes(count);
        groups=size_t(1)<<(8*prefix);
        tail=4-prefix;
        stride=tail+width(files);
        if (prefix) offsets=in.take(4*(groups+1));
        if (reserve_pages(count,dual)) gaps=in.take(pages);
        records=in.data;
        size_t slots=records.size()/stride;
        if (records.size()%stride || slots<count || slots-count>gaps.size()*(quantum-1))
            throw std::runtime_error("invalid binding directory size");
    }
    size_t offset(size_t n) const { return Reader{offsets.substr(n*4,4)}.number(); }

    // Validate the reserve once when pinning the mapping. Subsequent searches
    // only read their own two offsets and, at a boundary, the gap byte.
    void validate() const {
        size_t slots=records.size()/stride;
        if (prefix && (offset(0)!=0 || offset(groups)!=slots))
            throw std::runtime_error("bad binding endpoints");
        size_t padding=0;
        for (size_t i=0;i<gaps.size();++i) {
            size_t step=groups/pages;
            size_t start=offset(i*step),end=offset((i+1)*step);
            size_t gap=uint8_t(gaps[i]);
            if (end>slots || end%quantum || start>end || gap>=quantum || gap>end-start ||
                records.substr((end-gap)*stride,gap*stride).find_first_not_of(char(0))!=Text::npos)
                throw std::runtime_error("invalid binding page reserve");
            padding+=gap;
        }
        if (count+padding!=slots) throw std::runtime_error("bad binding row count");
    }

    // Give both linear replay and binary search the same exclusive row end.
    size_t limit(size_t next,size_t end) const {
        if (gaps.empty() || next%(groups/pages)) return end;
        return end-uint8_t(gaps[next/(groups/pages)-1]);
    }

    // The old file number may straddle machine words in the mapped table.
    Id file_at(size_t row,size_t files) const {
        Id file=0;
        std::memcpy(&file,records.data()+row*stride+tail,stride-tail);
        if (file>=files) throw std::runtime_error("bad binding file");
        return file;
    }

    // Output key width depends on the exact surviving row count. For pure
    // insertions every old file survives and no preliminary pass is needed.
    size_t survivors(const std::vector<Id>& remap,size_t kept) const {
        if (kept==remap.size()) return count;
        size_t total=0;
        visit(remap,[&](Posting){ ++total; });
        return total;
    }

    // Reconstruct full keys while streaming old buckets. Remapping preserves
    // path order, so no survivor needs an allocated posting or another sort.
    template<class Emit>
    void visit(const std::vector<Id>& remap,Emit emit) const {
        size_t row=0;
        for (size_t group=0;group<groups;++group) {
            size_t stop=prefix ? offset(group+1) : count;
            size_t end=limit(group+1,stop);
            if (end<row || end>stop || stop>records.size()/stride)
                throw std::runtime_error("bad binding range");
            Id high=prefix ? Id(group)<<(8*tail) : 0;
            for (;row<end;++row) {
                Id file=remap[file_at(row,remap.size())];
                if (file==unknown) continue;
                Id key=0;
                std::memcpy(&key,records.data()+row*stride,tail);
                emit(Posting{key|high,file});
            }
            row=stop;
        }
    }

    // Limit search to the mapped prefix range without allocating decoded rows.
    void lookup(Id wanted,size_t files,std::set<Id>& result) const {
        size_t lo=0,hi=records.size()/stride;
        if (prefix) {
            size_t group=wanted>>(8*tail);
            lo=offset(group);
            hi=limit(group+1,offset(group+1));
            if (lo>hi || hi>records.size()/stride) throw std::runtime_error("bad binding range");
            wanted&=(Id(1)<<(8*tail))-1;
        }
        auto at=[&](size_t i) {
            Id key=0;
            std::memcpy(&key,records.data()+i*stride,tail);
            return key;
        };
        size_t end=hi;
        while (lo<hi) {
            auto mid=lo+(hi-lo)/2;
            if (at(mid)<wanted) lo=mid+1;
            else hi=mid;
        }
        for (;lo<end && at(lo)==wanted;++lo) result.insert(file_at(lo,files));
    }
};

// Encode a sorted stream from either a cold build or a merge. Reserve the
// prefix table up front because changing row count can change the key width.
class Encoder {
    Writer out;
    size_t count,bytes,tail,groups,next=0;
    Id emitted=0,padding=0;
    bool paged;

    // Delimit each page in multiples of quantum rows. Empty prefixes
    // share the next slot, so an unused page consumes no payload bytes.
    void seal_page(size_t page) {
        auto gap=Id((quantum-(emitted+padding)%quantum)%quantum);
        out.data[sizeof(Id)*(groups+2)+page]=char(gap);
        out.data.append(gap*(bytes+tail),char(0));
        padding+=gap;
    }

    // Each entry gives the first row of a group. Empty groups share offsets.
    void fill_through(size_t group) {
        while (next<=group) {
            if (paged && next && next%(groups/pages)==0) seal_page(next/(groups/pages)-1);
            Id start=emitted+padding;
            std::memcpy(out.data.data()+sizeof(Id)*(1+next),&start,sizeof(Id));
            ++next;
        }
    }
public:
    Encoder(size_t count,size_t files,bool dual):count(count),bytes(width(files)),tail(4-prefix_bytes(count)),
        groups(tail==4 ? 0 : size_t(1)<<(8*(4-tail))),paged(reserve_pages(count,dual)) {
        size_t header=sizeof(Id)*(groups ? groups+2 : 1)+(paged ? pages : 0);
        size_t slots=count+(paged ? pages*(quantum-1) : 0);
        out.data.reserve(header+slots*(tail+bytes));
        out.number(Id(count));
        out.data.resize(header);
    }

    void append(Posting row) {
        if (groups) fill_through(row.first>>(8*tail));
        out.data.append(reinterpret_cast<const char*>(&row.first),tail);
        out.data.append(reinterpret_cast<const char*>(&row.second),bytes);
        ++emitted;
    }

    // Copy contiguous rows of one prefix when both wire widths and file
    // ordinals are unchanged. Recreate page reserves from the new counts.
    void append_range(size_t group,Text records) {
        if (records.empty()) return;
        if (groups) fill_through(group);
        out.data.append(records);
        emitted+=Id(records.size()/(bytes+tail));
    }

    // The final offset is the exclusive end of the last group.
    std::string finish() {
        if (emitted!=count) throw std::logic_error("incomplete binding merge");
        if (groups) fill_through(groups);
        return std::move(out.data);
    }
};
}
