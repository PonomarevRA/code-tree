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

// The directory stores row numbers. Keep all remaining key bits in the rows
// so compression cannot add candidates. Reads tolerate unaligned records.
struct Directory {
    size_t prefix,tail,stride;
    Text offsets,records;
    Directory(Text payload,size_t files) {
        Reader in{payload};
        size_t count=in.number();
        prefix=prefix_bytes(count);
        tail=4-prefix;
        stride=tail+width(files);
        if (prefix) offsets=in.take(4*((size_t(1)<<(8*prefix))+1));
        if (count>in.data.size()/stride || in.data.size()!=count*stride)
            throw std::runtime_error("invalid binding directory size");
        records=in.data;
    }
    size_t offset(size_t n) const { return Reader{offsets.substr(n*4,4)}.number(); }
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
        auto count=records.size()/stride;
        if (kept==remap.size()) return count;
        size_t total=0;
        for (size_t row=0;row<count;++row)
            total+=remap[file_at(row,remap.size())]!=unknown;
        return total;
    }

    // Reconstruct full keys while streaming old buckets. Remapping preserves
    // path order, so no survivor needs an allocated posting or another sort.
    template<class Emit>
    void visit(const std::vector<Id>& remap,Emit emit) const {
        size_t count=records.size()/stride;
        size_t groups=prefix ? size_t(1)<<(8*prefix) : 1;
        if (prefix && (offset(0)!=0 || offset(groups)!=count))
            throw std::runtime_error("bad binding endpoints");
        size_t row=0;
        for (size_t group=0;group<groups;++group) {
            size_t end=prefix ? offset(group+1) : count;
            if (end<row || end>count) throw std::runtime_error("bad binding range");
            Id high=prefix ? Id(group)<<(8*tail) : 0;
            for (;row<end;++row) {
                Id file=remap[file_at(row,remap.size())];
                if (file==unknown) continue;
                Id key=0;
                std::memcpy(&key,records.data()+row*stride,tail);
                emit(Posting{key|high,file});
            }
        }
    }

    // Limit search to the mapped prefix range without allocating decoded rows.
    void lookup(Id wanted,size_t files,std::set<Id>& result) const {
        size_t lo=0,hi=records.size()/stride;
        if (prefix) {
            size_t group=wanted>>(8*tail);
            lo=offset(group);
            hi=offset(group+1);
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
    Id emitted=0;

    // Each entry gives the first row of a group. Empty groups share offsets.
    void fill_through(size_t group) {
        while (next<=group) {
            std::memcpy(out.data.data()+sizeof(Id)*(1+next),&emitted,sizeof(Id));
            ++next;
        }
    }
public:
    Encoder(size_t count,size_t files):count(count),bytes(width(files)),tail(4-prefix_bytes(count)),
        groups(tail==4 ? 0 : size_t(1)<<(8*(4-tail))) {
        size_t header=sizeof(Id)*(groups ? groups+2 : 1);
        out.data.reserve(header+count*(tail+bytes));
        out.number(Id(count));
        out.data.resize(header);
    }

    void append(Posting row) {
        if (groups) fill_through(row.first>>(8*tail));
        out.data.append(reinterpret_cast<const char*>(&row.first),tail);
        out.data.append(reinterpret_cast<const char*>(&row.second),bytes);
        ++emitted;
    }

    // The final offset is the exclusive end of the last group.
    std::string finish() {
        if (emitted!=count) throw std::logic_error("incomplete binding merge");
        if (groups) fill_through(groups);
        return std::move(out.data);
    }
};
}
