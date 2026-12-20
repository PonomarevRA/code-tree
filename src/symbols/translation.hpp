#pragma once
#include "wire.hpp"
#include "snapshot.hpp"

namespace ct::symbols {
// Base pages never move. Their name order survives any monotone subset
// of the original ordinals. Gaps are tombstones, additions are sorted
// separately by (name,current id) and merged at query time.
struct Translation {
    struct Run { Id first,end,current; };
    // At most one extra run per inserted or removed symbol plus the first.
    static constexpr Id maxChanges=4096;
    static constexpr size_t maxBytes=(3+3*(maxChanges+1)+maxChanges)*sizeof(Id);
    Id base=0;
    std::vector<Run> runs;
    std::vector<Id> additions;

    // Bound worst-case query work across arbitrary chains of deletions.
    size_t budget() const { return std::min<Id>(maxChanges,base/8); }

    // A missing target has been removed or replaced in a later revision.
    Id translate(Id id) const {
        if (id>=base) throw std::runtime_error("bad base symbol");
        auto it=std::upper_bound(runs.begin(),runs.end(),id,
            [](Id key,const Run& run){return key<run.first;});
        if (it==runs.begin() || id>=(--it)->end) return unknown;
        return it->current+(id-it->first);
    }

    // Merge contiguous ranges with the same displacement.
    void keep(Id first,Id end,Id current) {
        if (!runs.empty()) {
            auto& last=runs.back();
            if (last.end==first && last.current+(first-last.first)==current) {
                last.end=end;
                return;
            }
        }
        runs.push_back({first,end,current});
    }

    // Intersect consecutive old-file ranges with the surviving base runs.
    // cursor advances only forward because both revisions order files by path.
    void retain(const Translation& prior,size_t& cursor,Id old,Id count,Id current) {
        while (cursor<prior.runs.size()) {
            auto r=prior.runs[cursor];
            if (r.current>=old+count) break;
            Id stop=r.current+(r.end-r.first);
            Id left=std::max(old,r.current),right=std::min(old+count,stop);
            if (left<right) keep(r.first+(left-r.current),r.first+(right-r.current),current+(left-old));
            if (stop>old+count) break;
            ++cursor;
        }
    }

    // Complement the surviving ranges. Excessive churn triggers a new dense base.
    bool complete(const Snapshot& graph) {
        Id live=0;
        for (auto r:runs) live+=r.end-r.first;
        if (uint64_t(base-live)+(graph.size()-live)>budget()) return false;
        Id next=0;
        for (auto r:runs) {
            while (next<r.current) additions.push_back(next++);
            next=r.current+(r.end-r.first);
        }
        while (next<graph.size()) additions.push_back(next++);
        std::sort(additions.begin(),additions.end(),[&](Id a,Id b) {
            Text x=graph.text(graph.node(a).name),y=graph.text(graph.node(b).name);
            return x==y ? a<b : x<y;
        });
        return true;
    }

    // Store flat words so the footer has a simple upper bound.
    std::string encode() const {
        Writer out;
        out.number(base);
        out.number(Id(runs.size()));
        for (auto r:runs) {
            out.number(r.first);
            out.number(r.end);
            out.number(r.current);
        }
        out.number(Id(additions.size()));
        for (Id id:additions) out.number(id);
        return std::move(out.data);
    }

    // Reject overlaps, holes in the current domain and oversized overlays.
    void decode(Text payload,Id count) {
        Reader input{payload};
        base=input.number();
        Id n=input.number(),end=0,next=0,live=0;
        if (base==unknown || n>budget()+1) throw std::runtime_error("bad symbol table");
        for (Id i=0;i<n;++i) {
            Run r{input.number(),input.number(),input.number()};
            if (r.first<end || r.first>=r.end || r.end>base || r.current<next ||
                uint64_t(r.current)+(r.end-r.first)>count)
                throw std::runtime_error("bad symbol range");
            runs.push_back(r);
            end=r.end;
            next=r.current+(end-r.first);
            live+=end-r.first;
        }
        Id m=input.number();
        if (m!=count-live || uint64_t(base-live)+m>budget())
            throw std::runtime_error("bad symbol additions");
        for (Id i=0;i<m;++i) additions.push_back(input.number());
        input.end();
        auto sorted=additions;
        std::sort(sorted.begin(),sorted.end());
        next=0;
        auto it=sorted.begin();
        for (auto r:runs) {
            while (it!=sorted.end() && *it==next) { ++it; ++next; }
            if (next!=r.current) throw std::runtime_error("missing symbol addition");
            next+=r.end-r.first;
        }
        while (it!=sorted.end() && *it==next) { ++it; ++next; }
        if (next!=count || it!=sorted.end()) throw std::runtime_error("bad symbol addition");
    }
};
}
