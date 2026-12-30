#pragma once
#include "../codec.hpp"

namespace ct {
// Merge old redirected pages with new, sorted edits. Existing overflow
// payloads are borrowed from the pinned snapshot until publication finishes.
class EdgeRedirects {
    struct Page {
        size_t index;
        codec::Range prior;
        std::string encoded;

        size_t size() const { return encoded.empty()?prior.size():encoded.size(); }
    };
    std::vector<Page> pages;
    size_t cursor=0,reused=0;

    // A generation owns exactly one copy of each live redirect. An edit
    // matching the in-line slot retires the old redirect without a chain.
    void retain_before(const codec::Directory& directory,size_t index) {
        const auto& prior=directory.overflow();
        while (cursor<prior.size()) {
            auto item=prior.entry(cursor);
            if (item.page>=index) break;
            pages.push_back({item.page,prior.payload(item),{}});
            ++cursor;
        }
    }

public:
    bool empty() const { return pages.empty(); }

    // Restoring an unchanged encoding to its primary slot is physical I/O,
    // but does not count as a new page encoding.
    size_t changed(const codec::Replacements& edits) const { return edits.size()-reused; }

    // When a whole group fits again, retire its old directory entries. Pages
    // with unchanged contents can move back without a new encoding.
    void restore(const codec::Directory& directory,size_t first,size_t stop,size_t unchanged) {
        retain_before(directory,first);
        const auto& prior=directory.overflow();
        while (cursor<prior.size() && prior.entry(cursor).page<stop) ++cursor;
        reused+=unchanged;
    }

    // Replace every resized page in a protected group by an equal-length
    // tombstone. Other pages keep both their offsets and their encoded bytes.
    void protect(const codec::Directory& directory,std::span<codec::Replacement> edits) {
        const auto& prior=directory.overflow();
        for (auto& edit:edits) {
            retain_before(directory,edit.index);
            if (cursor<prior.size() && prior.entry(cursor).page==edit.index) ++cursor;
            size_t capacity=directory.slots(edit.index).size();
            if (edit.bytes.size()==capacity) continue;
            if (capacity==0) throw std::runtime_error("missing edge slot");
            pages.push_back({edit.index,{},std::move(edit.bytes)});
            edit.bytes.assign(capacity,'\0');
            edit.bytes.front()=char(codec::EdgeOverflow::marker);
        }
    }

    // Carry untouched redirects through later edits and metadata-only updates.
    void finish(const codec::Directory& directory) {
        retain_before(directory,SIZE_MAX);
    }

    // Emit the small sorted index first. Relative, gapless payload offsets
    // allow streaming without retaining a second copy of relocated pages.
    void write(const auto& emit) const {
        auto count=uint32_t(pages.size());
        emit(codec::Bytes(reinterpret_cast<const char*>(&count),sizeof(count)));
        uint64_t offset=0;
        for (const auto& page:pages) {
            codec::EdgeRedirect entry{uint32_t(page.index),uint32_t(page.size()),offset};
            emit(codec::Bytes(reinterpret_cast<const char*>(&entry),sizeof(entry)));
            offset+=page.size();
        }
        for (const auto& page:pages) {
            if (page.encoded.empty()) page.prior.visit(emit);
            else emit(page.encoded);
        }
    }
};
}
