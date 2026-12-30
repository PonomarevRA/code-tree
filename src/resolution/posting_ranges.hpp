#pragma once
#include "resolution/postings.hpp"
#include <iterator>
#include <optional>

namespace ct::storage::postings {
// A file may consume the same bucket through several lexical and typed
// keys, or through repeated calls. Remove it only when the last use goes.
inline void canonicalize(std::vector<Posting>& rows) {
    std::sort(rows.begin(),rows.end());
    rows.erase(std::unique(rows.begin(),rows.end()),rows.end());
}

// Edit sorted, disjoint pairs within one USE2 directory. No reserved row
// participates in a search, even when a real key and file are both zero.
class RangeMerge {
    const Directory& prior;
    size_t files;
    Encoder output;

    // Recover only the suffix. A binary search never leaves its prefix.
    Posting at(size_t row) const {
        Id suffix=0;
        std::memcpy(&suffix,prior.records.data()+row*prior.stride,prior.tail);
        return {suffix,prior.file_at(row,files)};
    }

    // An equal key may belong to thousands of files. Search the pair so
    // the cost stays logarithmic even inside such a high-fanout bucket.
    size_t position(size_t start,size_t end,Posting wanted,bool erase) const {
        size_t stop=end;
        while (start<end) {
            auto mid=start+(end-start)/2;
            if (at(mid)<wanted) start=mid+1;
            else end=mid;
        }
        if (erase!=(start<stop && at(start)==wanted))
            throw std::runtime_error("inconsistent binding posting");
        return start;
    }

    // Preserve spans of unchanged, sorted records without reconstructing
    // keys, visiting file ordinals or emitting individual pairs.
    void copy(size_t group,size_t first,size_t end) {
        if (first==end) return;
        output.append_range(group,prior.records.substr(first*prior.stride,(end-first)*prior.stride));
    }

public:
    RangeMerge(const Directory& prior,size_t files,size_t count):
            prior(prior),files(files),output(count,files,true) {}

    // Walk prefix metadata only. Within each prefix, splice the edits in
    // key order and let the normal encoder seal changed and empty pages.
    std::string run(const std::vector<Posting>& removed,const std::vector<Posting>& added) {
        auto drop=removed.begin(),put=added.begin();
        size_t start=0;
        for (size_t group=0;group<prior.groups;++group) {
            auto stop=prior.prefix ? prior.offset(group+1) : prior.count;
            auto end=prior.limit(group+1,stop);
            if (start>end || end>stop || stop>prior.records.size()/prior.stride)
                throw std::runtime_error("bad binding range");
            while (drop!=removed.end() || put!=added.end()) {
                bool erase=put==added.end() || (drop!=removed.end() && *drop<*put);
                auto& next=erase ? drop : put;
                Posting wanted=*next;
                if (prior.prefix) {
                    if ((wanted.first>>(8*prior.tail))!=group) break;
                    wanted.first&=(Id(1)<<(8*prior.tail))-1;
                }
                auto row=position(start,end,wanted,erase);
                copy(group,start,row);
                if (!erase) output.append(*next);
                start=row+size_t(erase);
                ++next;
            }
            copy(group,start,end);
            start=stop;
        }
        return output.finish();
    }
};

// Canonical input sets cover only replaced files. All other pairs retain
// their ordinals. A wire layout transition requires the ordinary re-encode.
inline std::optional<std::string> patch(const Directory& prior,size_t files,
        const std::vector<Posting>& before,const std::vector<Posting>& after) {
    if (before.size()>prior.count) throw std::runtime_error("invalid binding replacement");
    size_t count=prior.count-before.size()+after.size();
    bool paged=!prior.gaps.empty();
    if (prior.prefix!=prefix_bytes(count) || reserve_pages(count,true)!=paged)
        return std::nullopt;
    std::vector<Posting> removed,added;
    std::set_difference(before.begin(),before.end(),after.begin(),after.end(),std::back_inserter(removed));
    std::set_difference(after.begin(),after.end(),before.begin(),before.end(),std::back_inserter(added));
    return RangeMerge(prior,files,count).run(removed,added);
}
}
