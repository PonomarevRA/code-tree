#pragma once
#include "../snapshot.hpp"
#include "edge_redirects.hpp"
#include "../storage/scratch.hpp"

namespace ct {
// Compute canonical tail bytes from a new page or from the old numeric
// rows. A former reserve can shrink again after a small edit to the prefix.
template<class T> std::string edge_tail(const Table<T>& table,size_t last,size_t prefix,
                                        const codec::Replacement* replacement) {
    std::string tail;
    if (replacement) tail=replacement->bytes;
    else {
        std::array<T,codec::rows> rows;
        table.copy_rows(last*codec::rows,rows);
        codec::block(tail,Text(reinterpret_cast<const char*>(rows.data()),sizeof(rows)),sizeof(T),true);
    }
    codec::align_edge(tail,prefix,sizeof(T));
    return tail;
}

// Only the untouched redirects in this group contribute their old payload
// sizes to a new layout. A fresh edit supersedes its old redirect entirely.
inline std::vector<codec::EdgeRedirect> carried_pages(const codec::EdgeOverflow& old,
                      size_t cursor,size_t last,std::span<const codec::Replacement> edits) {
    std::vector<codec::EdgeRedirect> carried;
    for (;cursor<old.size();++cursor) {
        auto item=old.entry(cursor);
        if (item.page>=last) break;
        while (!edits.empty() && edits.front().index<item.page) edits=edits.subspan(1);
        if (edits.empty() || edits.front().index!=item.page) carried.push_back(item);
    }
    return carried;
}

// Move previously relocated pages back in order, only if the *whole* group
// fits again. Borrowing a page's encoding avoids another compression pass.
inline void restore_prefix(const codec::EdgeOverflow& old,std::span<const codec::EdgeRedirect> carried,
                           std::span<codec::Replacement> edits,codec::Replacements& adjusted) {
    for (auto item:carried) {
        while (!edits.empty() && edits.front().index<item.page) {
            adjusted.push_back(std::move(edits.front()));
            edits=edits.subspan(1);
        }
        adjusted.push_back({item.page,std::string(item.size,'\0')});
        old.payload(item).copy(adjusted.back().bytes.data());
    }
    for (auto& edit:edits) adjusted.push_back(std::move(edit));
}

// Preserve a full group's physical slots when its reserve cannot hold an
// edit, even when a single file covers every page within the group.
// Pre-reserve writers still migrate their unaligned groups on the next edit.
template<class T> void align_edge_group(const Table<T>& table,size_t stop,bool sparse,
                                        std::span<codec::Replacement> edits,
                                        codec::Replacements& adjusted,EdgeRedirects& redirects) {
    constexpr auto group=codec::edge_group;
    auto first=stop-group,last=stop-1;
    const auto& directory=table.directory();
    size_t length=directory.slots(first,group).size();
    bool aligned=codec::edge_reserve(length)==0;
    if (aligned && edits.empty()) return;
    bool replaced=!edits.empty() && edits.back().index==last;
    auto prefixEdits=replaced?edits.first(edits.size()-1):edits;
    auto prior=directory.slots(last);
    size_t prefix=length-prior.size();
    const auto& old=directory.overflow();
    auto cursor=old.lower_bound(first);
    bool pinned=cursor<old.size() && old.entry(cursor).page<stop;
    auto carried=carried_pages(old,cursor,last,prefixEdits);
    size_t revised=prefix;
    for (const auto& edit:prefixEdits) {
        revised-=directory.slots(edit.index).size();
        revised+=edit.bytes.size();
    }
    for (auto item:carried) {
        revised-=directory.slots(item.page).size();
        revised+=item.size;
    }
    if (!replaced && !pinned && revised==prefix && aligned) {
        for (auto& edit:edits) adjusted.push_back(std::move(edit));
        return;
    }
    auto tail=edge_tail(table,last,revised,replaced?&edits.back():nullptr);
    std::string scratch;
    auto oldTail=directory.range(last).load(scratch,codec::block_limit<T>);
    if (aligned && revised+tail.size()>length && (pinned || sparse)) {
        // Keep the original prefix even if the boundary page was edited.
        // Do not manufacture a tail edit just to absorb the new payload.
        if (replaced) {
            edits.back().bytes=edge_tail(table,last,prefix,&edits.back());
            if (edits.back().bytes==oldTail) edits=prefixEdits;
        }
        redirects.protect(directory,edits);
        for (auto& edit:edits) adjusted.push_back(std::move(edit));
        return;
    }
    restore_prefix(old,carried,prefixEdits,adjusted);
    bool movedTail=prior.size()!=oldTail.size();
    if (pinned) {
        size_t unchanged=carried.size();
        if (movedTail && oldTail==tail) ++unchanged;
        redirects.restore(directory,first,stop,unchanged);
    }
    if (movedTail || oldTail!=tail) adjusted.push_back({last,std::move(tail)});
}

// Plan both the ordinary replacements and the sparse overflow directory
// before opening an output. Incomplete final groups lack a tail reserve.
template<class T> EdgeRedirects align_edge_edits(const Table<T>& table,size_t count,codec::Replacements& edits) {
    constexpr auto group=codec::edge_group;
    EdgeRedirects redirects;
    if (!table.padded() || count<group*codec::rows) return redirects;
    codec::Replacements adjusted;
    adjusted.reserve(edits.size());
    // If every full page is being rewritten, a new dense layout avoids
    // a second copy of an entire table. Existing redirects remain valid.
    const auto full=count/codec::rows;
    size_t fullEdits=edits.size();
    if (fullEdits && edits.back().index==full) --fullEdits;
    bool sparse=fullEdits<full;
    size_t next=0;
    for (size_t stop=group;stop<=full;stop+=group) {
        size_t begin=next;
        while (next<edits.size() && edits[next].index<stop) ++next;
        align_edge_group(table,stop,sparse,std::span(edits).subspan(begin,next-begin),adjusted,redirects);
    }
    while (next<edits.size()) adjusted.push_back(std::move(edits[next++]));
    redirects.finish(table.directory());
    edits=std::move(adjusted);
    return redirects;
}

// A page is reusable even after an ordinal shift if all its final numeric
// fields agree. Only dirty pages enter the spool. Reused ranges stay pinned
// until the writer has consumed the directory and all payload bytes.
class EdgeBlocks {
    struct Borrowed {
        size_t dirtyOffset;
        codec::Range bytes;
    };
    std::vector<Borrowed> borrowed;
    std::vector<uint64_t> starts;
    size_t borrowedBytes=0;
    std::string payload;
    storage::Scratch* spool;
    bool padded;

    size_t dirty_size() const { return (spool ? spool->size() : 0)+payload.size(); }
public:
    explicit EdgeBlocks(bool padded,storage::Scratch* spool=nullptr):spool(spool),padded(padded) {}

    // Append exactly one table page, including any short final page.
    template<class T> void append(std::span<const T> rows,const Table<T>* base) {
        auto index=starts.size();
        auto offset=dirty_size();
        starts.push_back(offset+borrowedBytes);
        bool boundary=padded && rows.size()==codec::rows && starts.size()%codec::edge_group==0;
        size_t prefix=boundary ? starts.back()-starts[starts.size()-codec::edge_group] : 0;
        auto prior=base ? base->matching_page(index,rows,padded) : codec::Range{};
        if (!prior.empty() && (!boundary || codec::edge_reserve(prefix+prior.size())==0)) {
            borrowed.push_back({offset,prior});
            borrowedBytes+=prior.size();
            return;
        }
        Text raw(reinterpret_cast<const char*>(rows.data()),rows.size_bytes());
        if (boundary) {
            std::string tail,scratch;
            codec::block(tail,raw,sizeof(T),true);
            codec::align_edge(tail,prefix,sizeof(T));
            if (!prior.empty() && prior.load(scratch,codec::rows*sizeof(T)*2+32)==tail) {
                borrowed.push_back({offset,prior});
                borrowedBytes+=prior.size();
                return;
            }
            payload.append(tail);
        } else codec::block(payload,raw,sizeof(T),padded);
        if (spool && payload.size()>=64*1024) {
            spool->write(payload);
            payload.clear();
        }
    }

    // Make offsets relative to the directory and return the number of
    // encoded pages. A removed trailing page has no entry in the new table.
    size_t finish() {
        starts.push_back(dirty_size()+borrowedBytes);
        auto header=starts.size()*sizeof(uint64_t);
        for (auto& pos:starts) pos+=header;
        return starts.size()-1-borrowed.size();
    }

    // A scratch window may split an encoded page. Interleave old ranges
    // by byte position, including runs before the first or after the last write.
    void replay(const auto& emit) const {
        emit(Text(reinterpret_cast<const char*>(starts.data()),starts.size()*sizeof(uint64_t)));
        auto next=borrowed.begin();
        size_t pos=0;
        auto consume=[&](Text chunk) {
            while (next!=borrowed.end() && next->dirtyOffset<=pos+chunk.size()) {
                auto count=next->dirtyOffset-pos;
                if (count) emit(chunk.substr(0,count));
                chunk.remove_prefix(count);
                pos+=count;
                next->bytes.visit(emit);
                ++next;
            }
            if (!chunk.empty()) emit(chunk);
            pos+=chunk.size();
        };
        if (spool) spool->replay(consume);
        consume(payload);
    }
};
}
