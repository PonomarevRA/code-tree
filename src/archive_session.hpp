#pragma once
#include "archive.hpp"
#include <map>

namespace ct {
// Overlay one logical file on the pinned generation. Keep only changed
// 4 KiB pages until every encoder and validation step has succeeded.
class ArchiveDelta {
    static constexpr size_t page=4096;
    const ArchiveView* source;
    std::string name;
    size_t length=0,original=0;
    std::map<size_t,std::string> dirty;
    using Borrowed=std::weak_ptr<const std::string>;
    Borrowed mapped,base;
    friend ArchiveStats archive_patch(const fs::path&,const ArchiveView&,std::span<const ArchivePatch>);
    void overwrite(size_t offset,Text bytes);
    void read_prior(size_t offset,char* dst,size_t count) const;
public:
    ArchiveDelta(const ArchiveView* view,std::string file,Borrowed prior);
    void append(const char* data,size_t count);
    WriteStats finish(Text header);
    void read(uint64_t offset,char* dst,size_t count) const;
    std::shared_ptr<const std::string> mapping();
    // Only completed, byte-compared pages qualify for direct reuse.
    bool unchanged(uint64_t offset,size_t count) const;
    ArchiveSource artifact() const;
};

// Only the calling thread's snapshot IO uses these virtual roots. Encoder
// workers process source text and never open snapshot artifacts.
class ArchiveSession {
    static thread_local ArchiveSession* active;
    ArchiveSession* prior;
    const ArchiveView* view;
    fs::path input,output;
    std::map<std::string,ArchiveDelta> changes;
    std::map<std::string,std::weak_ptr<const std::string>> cache;
    ArchiveStats publish_delta(const fs::path& path,std::span<const ArchiveSource> files) const;
public:
    ArchiveSession(const ArchiveView* source,const fs::path& path);
    ArchiveSession(const ArchiveSession&)=delete;
    ~ArchiveSession();
    const fs::path& next() const { return output; }
    static bool writing(const fs::path& folder);
    static ArchiveDelta* start(const fs::path& file);
    static ArchiveSource ranges(const fs::path& file);
    static std::shared_ptr<const std::string> open(const fs::path& file);
    ArchiveStats publish(const fs::path& path);
};
}
