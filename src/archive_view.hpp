#pragma once
#include "archive/format.hpp"
#include <list>
#include <mutex>
#include <sys/mman.h>
#include <unordered_map>

namespace ct::archive {
// Map exactly the committed prefix via the descriptor used for locking.
// Writers append after this generation. They only overwrite root slots,
// which readers never consult again after opening the archive.
class Mapping {
    void* address=MAP_FAILED;
    size_t length=0;
public:
    Mapping()=default;
    Mapping(const Mapping&)=delete;
    Mapping& operator=(const Mapping&)=delete;
    ~Mapping() { if (address!=MAP_FAILED) munmap(address,length); }

    void open(const Handle& file,uint64_t size) {
        if (size>SIZE_MAX) throw std::length_error("archive too large for address space");
        length=size;
        address=mmap(nullptr,length,PROT_READ,MAP_SHARED,file.fd,0);
        if (address==MAP_FAILED) fail("map archive");
    }

    // Compare against the pinned manifest without allocating a second copy.
    Text directory(const Root& root) const {
        if (root.offset>length || root.length>length-root.offset)
            throw std::runtime_error("archive directory outside committed prefix");
        return {static_cast<const char*>(address)+root.offset,size_t(root.length)};
    }

    // All input extents have already passed read_extent on the pinned root.
    Text data(const Chunk& ref) const {
        return {static_cast<const char*>(address)+ref.offset,ref.stored};
    }
};

// Only compressed payloads occupy LRU slots. Copy out a range before
// releasing the mutex so concurrent evictions cannot invalidate the bytes.
class PageCache {
    struct Entry {
        Chunk ref;
        std::unique_ptr<char[]> bytes;
    };
    std::list<Entry> slots;
    std::unordered_map<uint64_t,decltype(slots)::iterator> lookup;
    ArchiveCacheStats counters;
    std::mutex mutex;

    // Also bound the entry count for tiny final chunks. Payload accounting
    // excludes map nodes, the immutable directory and transient codec scratch.
    const char* load(const Chunk& ref,Text stored) {
        auto maxEntries=std::max<uint64_t>(1,counters.limit/minChunk);
        while (slots.size()>=maxEntries || counters.resident>counters.limit-ref.size) {
            const auto& last=slots.back().ref;
            lookup.erase(last.offset);
            counters.resident-=last.size;
            slots.pop_back();
            ++counters.evictions;
        }
        auto bytes=std::make_unique_for_overwrite<char[]>(ref.size);
        expand_chunk(stored,ref,bytes.get());
        slots.push_front({ref,std::move(bytes)});
        try {
            lookup.emplace(ref.offset,slots.begin());
        } catch (...) {
            slots.pop_front();
            throw;
        }
        counters.resident+=ref.size;
        return slots.front().bytes.get();
    }

    // Whole pages need no intermediate storage. Only the two partial ends
    // of an uncached read need a bounded workspace for LZ back-references.
    static void uncached(const Chunk& ref,Text stored,size_t skip,char* dst,size_t count) {
        if (count==ref.size) {
            expand_chunk(stored,ref,dst);
            return;
        }
        std::array<char,maxChunk> scratch;
        expand_chunk(stored,ref,scratch.data());
        std::memcpy(dst,scratch.data()+skip,count);
    }
public:
    explicit PageCache(size_t capacity) { counters.limit=capacity; }
    ArchiveCacheStats stats() {
        std::lock_guard lock(mutex);
        return counters;
    }

    // A physical offset is only a hint. Repeated references must agree on
    // lengths and checksums too, even when a valid page is already cached.
    void copy(const Chunk& ref,Text stored,size_t skip,char* dst,size_t count,size_t request) {
        if (ref.stored==ref.size) {
            check_payload(stored,ref);
            std::memcpy(dst,stored.data()+skip,count);
            return;
        }
        std::unique_lock lock(mutex);
        // A scan larger than the entire budget may reuse hot pages but
        // must not replace them with pages seen only once.
        bool admit=request<=counters.limit && ref.size<=counters.limit;
        auto it=lookup.find(ref.offset);
        if (it!=lookup.end()) {
            auto entry=it->second;
            if (bytes(entry->ref)!=bytes(ref)) throw std::runtime_error("conflicting archive references");
            if (admit) slots.splice(slots.begin(),slots,entry);
            ++counters.hits;
            std::memcpy(dst,entry->bytes.get()+skip,count);
            return;
        }
        ++counters.misses;
        if (admit) {
            std::memcpy(dst,load(ref,stored)+skip,count);
        } else {
            lock.unlock();
            uncached(ref,stored,skip,dst,count);
        }
    }
};

// End offsets let a range query locate its first chunk by binary search.
struct Artifact {
    struct Extent { uint64_t end; Chunk ref; };
    std::vector<Extent> chunks;
    bool present=false;
    uint64_t size() const { return chunks.empty()?0:chunks.back().end; }
};
}

namespace ct {
struct ArchiveView::State {
    archive::Mapping mapping;
    archive::PageCache pages;
    std::array<archive::Artifact,archive::names.size()> files;
    ArchiveStats stats;
    archive::Root root;
    struct stat identity{};

    // Pin the root and inode under a shared lock. Page decoding and
    // directory allocation read only immutable extents after release.
    State(const fs::path& path,size_t capacity):pages(capacity) {
        archive::Handle file(path,O_RDONLY);
        file.lock(LOCK_SH);
        root=archive::current(file,file.size());
        if (fstat(file.fd,&identity)) archive::fail("identify archive view");
        file.lock(LOCK_UN);
        mapping.open(file,root.offset+root.length);
        archive::Artifact* active=nullptr;
        auto start=[&](Id id,Id count) {
            active=&files[id];
            active->present=true;
            active->chunks.reserve(count);
        };
        auto add=[&](const archive::Chunk& ref) {
            active->chunks.push_back({active->size()+ref.size,ref});
        };
        stats=archive::visit_refs(file,root,start,add);
    }

    const archive::Artifact* find(Text name) const {
        for (Id i=0;i<files.size();++i)
            if (files[i].present && name==archive::names[i]) return &files[i];
        return nullptr;
    }
    const archive::Artifact& require(Text name) const {
        if (auto file=find(name)) return *file;
        throw std::invalid_argument("missing archive artifact");
    }
};

}
