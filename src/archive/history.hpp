#pragma once
#include "archive_view.hpp"
#include <optional>

namespace ct::archive {
// A save followed by undo often needs chunks that just left the active
// directory. The other root is a source of hints only. Never replay it or
// depend on its availability for the correctness of an append.
class History {
    Root root;
    Text table,page;
    size_t nextPage=0,pageEnd=0;
    std::string decodedPage,decodedChunk;
    // Bound extra reads even when every chunk in the new snapshot changes.
    static constexpr size_t maxTable=128*1024;
    size_t probes=64;

    // Look at the same logical descriptor position. Positions increase as
    // the new manifest is built, so unrelated pages can be skipped unopened.
    Text page_suffix(const Mapping& mapping,size_t position) {
        while (position>=pageEnd) {
            Reader reader{table.substr(nextPage)};
            auto ref=read_extent(reader,root.offset,maxPage);
            if ((!reader.empty() && ref.size<minPage) || ref.size>root.directoryBytes-pageEnd)
                throw std::runtime_error("invalid historical page size");
            nextPage+=sizeof(Chunk);
            pageEnd+=ref.size;
            if (position<pageEnd) page=checked_chunk(mapping.data(ref),ref,decodedPage);
        }
        if (pageEnd-position>page.size()) throw std::runtime_error("historical page order");
        return page.substr(page.size()-(pageEnd-position));
    }

    // Rolling cuts may split one descriptor across two pages. Copy its
    // first part before reusing the page decoding buffer.
    Chunk descriptor(const Mapping& mapping,size_t position,bool paged,size_t maximum) {
        Reader reader{paged ? page_suffix(mapping,position) : table.substr(position)};
        if (reader.data.size()>=sizeof(Chunk)) return read_extent(reader,root.offset,maximum);
        std::array<char,sizeof(Chunk)> split;
        auto n=reader.data.size();
        std::memcpy(split.data(),reader.data.data(),n);
        Reader next{page_suffix(mapping,position+n)};
        std::memcpy(split.data()+n,next.take(sizeof(Chunk)-n).data(),sizeof(Chunk)-n);
        Reader joined{Text(split.data(),split.size())};
        return read_extent(joined,root.offset,maximum);
    }

public:
    // Only consider the preceding generation, fully inside the immutable
    // prefix. A vacuum may leave both slots pointing at the same table.
    void pin(const Root& previous,const Root& active) {
        if (!previous.generation || previous.generation+1!=active.generation ||
            previous.offset<header || previous.offset>=active.offset ||
            !previous.length || previous.length>active.offset-previous.offset) return;
        if (previous.directoryBytes) {
            if (previous.directoryBytes<=maxPage || previous.directoryBytes>maxManifest ||
                previous.length>maxTable || previous.length%sizeof(Chunk) ||
                previous.length/sizeof(Chunk)>(previous.directoryBytes+minPage-1)/minPage) return;
        } else if (previous.length>maxPage) return;
        root=previous;
    }

    // Check the table lazily on the first active-index miss. Independently
    // validate each extent, its frame and the exact caller-supplied bytes.
    std::optional<Chunk> find(const Mapping& mapping,size_t position,bool directory,
                              uint64_t hash,Text data) {
        if (!root.generation || !probes || (directory && !root.directoryBytes)) return {};
        --probes;
        try {
            if (table.empty()) {
                table=mapping.directory(root);
                if (digest(table)!=root.hash) {
                    probes=0;
                    return {};
                }
            }
            bool paged=!directory && root.directoryBytes;
            auto length=paged ? root.directoryBytes : root.length;
            if (position>length || sizeof(Chunk)>length-position) return {};
            auto ref=descriptor(mapping,position,paged,directory ? maxPage : maxChunk);
            if (ref.hash==hash && ref.size==data.size() &&
                checked_chunk(mapping.data(ref),ref,decodedChunk)==data) return ref;
        } catch (const std::runtime_error&) {
            // Damage outside the active generation must never block a save.
            probes=0;
        }
        return {};
    }
};
}
