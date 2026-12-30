#pragma once
#include "storage/catalog.hpp"

namespace ct::storage {
std::string encode_file(Text path,const Unit&,Spool&,bool semantic,Writer&);
}

namespace ct::storage::catalog {
// An insertion inside a file can move every later node without changing
// any path. Existing rows retain their original directory end on replacement.
// Both the row count and membership must match for prefix coding to survive.
inline bool same_paths(const Files& files,const Spool& spool) {
    if (spool.stable) return true;
    if (!spool.relative || spool.pages.empty() || spool.cached_files!=files.size()) return false;
    return std::all_of(files.begin(),files.end(),[](const auto& entry) {
        return entry.second.directoryEnd!=0;
    });
}

// Relative frames retain their bytes under node shifts. Replacements must
// recalculate the leaf digest even if the encoded length is unchanged.
inline bool reusable(Files::const_iterator it,size_t ordinal,size_t count,bool relative) {
    for (size_t n=0;n<count;++n,++it) {
        const auto& unit=it->second;
        if (!unit.stored_length || (!relative && unit.base!=unit.old) || unit.priorFile!=ordinal+n) return false;
    }
    return true;
}

// Accumulate spans of original frames and flush only around new records.
// Never seek through the path of the previous revision after a callback.
struct PageWriter {
    BlockWriter& output;
    Spool& spool;
    bool semantic;
    size_t begin=0,end=0;
    Writer row;

    // Coalesce consecutive verified bytes, even across page boundaries.
    void flush() {
        if (begin<end) output.write(spool.cache->view().data()+begin,end-begin);
        begin=end=0;
    }
    void reuse(Text bytes) {
        auto offset=size_t(bytes.data()-spool.cache->view().data());
        if (offset!=end) { flush(); begin=offset; }
        end=offset+bytes.size();
    }

    // Publish a single compressed frame and fold its payload into this leaf.
    size_t frame(Text path,const Unit& unit,uint64_t& digest) {
        if (unit.stored_length && (spool.relative || unit.base==unit.old)) {
            auto bytes=spool.cache->view().substr(unit.stored_offset-sizeof(Id),sizeof(Id)+unit.stored_length);
            reuse(bytes);
            digest=hash(bytes.substr(sizeof(Id)),digest);
            return unit.stored_length;
        }
        flush();
        auto record=encode_file(path,unit,spool,semantic,row);
        if (record.size()>=unknown) throw std::length_error("cache entry too large");
        Id length=Id(record.size());
        digest=hash(record,digest);
        output.write(reinterpret_cast<const char*>(&length),sizeof(length));
        output.write(record.data(),length);
        return length;
    }

    // Recompute one leaf using the same alignment as standalone fact groups.
    FilePage changed(Files::const_iterator& it,size_t count,FilePage prior) {
        FilePage page=prior;
        page.digest=seed;
        page.projects=false;
        FactGroups group;
        for (size_t n=0;n<count;++n,++it) {
            const auto& [path,unit]=*it;
            page.projects|=semantic && !project_provider(path).empty();
            page.directoryEnd+=directory_bytes(path,page.last,unit);
            if (spool.relative) page.directoryEnd+=width(unit.tagBytes())+unit.tagBytes();
            page.last=path;
            page.nodeEnd=unit.base+unit.count;
            auto size=frame(path,unit,page.digest);
            page.recordEnd+=sizeof(Id)+size;
            if (auto fill=group.advance(size)) {
                flush();
                static constexpr char zeros[FactGroups::alignment]={};
                output.write(zeros,fill);
                page.recordEnd+=fill;
            }
        }
        return page;
    }

    // A preceding page may have grown. Rebase both independent cursors
    // without visiting the frames or summaries of an unchanged page again.
    FilePage retained(size_t index,FilePage prior) {
        auto old=spool.preceding(index);
        auto page=spool.pages.at(index);
        auto length=page.recordEnd-old.recordEnd;
        reuse(spool.frames.substr(old.recordEnd,length));
        page.nodeEnd=prior.nodeEnd+(page.nodeEnd-old.nodeEnd);
        page.recordEnd=prior.recordEnd+length;
        page.directoryEnd=prior.directoryEnd+(page.directoryEnd-old.directoryEnd);
        return page;
    }

    // Only a stable file set allows original prefix lengths to be reused.
    uint64_t write(const Files& files,uint64_t header) {
        Writer table;
        size_t total=spool.partial()?spool.cached_files:files.size();
        if (total>=unknown) throw std::length_error("too many cached files");
        table.number(Id(total));
        auto it=files.begin();
        FilePage page;
        uint64_t digest=seed;
        auto cursor=files.begin();
        const bool retainedPaths=!spool.pages.empty() && same_paths(files,spool);
        for (size_t ordinal=0;ordinal<total;ordinal+=FilePage::rows) {
            size_t index=ordinal/FilePage::rows;
            size_t count=std::min(FilePage::rows,total-ordinal);
            if (spool.partial() && index!=spool.selected) {
                page=retained(index,page);
            } else if (retainedPaths && reusable(it,ordinal,count,spool.relative)) {
                page=retained(index,page);
                std::advance(it,count);
            } else {
                page=changed(it,count,page);
            }
            append(table,page);
            if (spool.relative) {
                // Sparse updates already computed the new suffix while
                // publishing metadata. Other paths own a complete file map.
                if (spool.partial()) digest=spool.manifests.at(index);
                else {
                    for (size_t n=0;n<count;++n,++cursor)
                        digest=hash(cursor->first,digest)^cursor->second.fingerprint;
                }
                table.number(Id(digest));
                table.number(Id(digest>>32));
            }
        }
        flush();
        uint64_t size=table.data.size();
        output.write(table.data.data(),size);
        output.write(reinterpret_cast<const char*>(&size),sizeof(size));
        return hash(table.data,header);
    }
};
}
