#pragma once
#include <array>
#include <filesystem>
#include <string_view>

namespace ct {
// Application bytes only. Filesystem metadata and device writes are not counted.
struct WriteStats {
    size_t size=0,written=0,blocks=0;
    bool cloned=false;
};

// Build a standalone immutable revision in an unpublished directory. The first
// page stays pending so its checksum can be supplied after the last section.
class BlockWriter {
    class ArchiveDelta* overlay=nullptr;
    static constexpr size_t page=4096;
    using Page=std::array<char,page>;
    Page first,tail;
    int fd=-1;
    WriteStats stats;

    void flush(size_t offset,const Page& data,size_t length);
public:
    BlockWriter(const std::filesystem::path& target,const std::filesystem::path& base);
    ~BlockWriter();
    BlockWriter(const BlockWriter&)=delete;
    BlockWriter& operator=(const BlockWriter&)=delete;
    void write(const char* data,size_t length);
    WriteStats finish(std::string_view header={});
};
}
