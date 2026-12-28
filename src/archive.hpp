#pragma once
#include "snapshot.hpp"
#include <future>
#include <functional>
#include <memory>
#include <span>

namespace ct {
// bytes and chunks describe logical files. written counts bytes sent to
// the destination, including archive metadata. reused counts saved writes.
// forwarded is its subset copied directly from byte-compared clean pages.
struct ArchiveStats {
    uint64_t generation=0,files=0,bytes=0,written=0,chunks=0,reused=0,forwarded=0;
};

// Logical occupants of the selected generation, measured in file bytes.
// The inactive root may still refer to ranges classified as dead here.
struct ArchiveSpace {
    uint64_t generation=0,fileBytes=0,liveBytes=0,deadBytes=0,tailBytes=0;
    uint64_t payloadBytes=0,directoryBytes=0,sharedBytes=0,gaps=0,largestGapBytes=0;
    bool recommended=false;
};

// Inspect the directory and extents without reading the payload.
ArchiveSpace archive_space(const fs::path& path);

enum class VacuumMode { manual, automatic, full };

struct ArchiveVacuum {
    uint64_t generation=0,beforeBytes=0,afterBytes=0,written=0;
    bool compacted=false;
    // Nonzero errno means rename succeeded but directory durability is unknown.
    int directorySyncError=0;
    ArchiveSpace before{},after{};
};

// Atomically replace the path only after checking the original generation.
// Automatic mode respects the space threshold. Full mode regenerates
// every chunk from the logical artifacts, even for a clean archive.
ArchiveVacuum archive_vacuum(const fs::path& path,VacuumMode mode=VacuumMode::manual,uint64_t expected=0);

// Pin before launching a worker. Retain the future and call get() for the
// result or publication error. Dropping the last future may wait for the job.
std::future<ArchiveVacuum> archive_vacuum_async(const fs::path& path,VacuumMode mode=VacuumMode::manual,
                                               uint64_t expected=0);

struct ArchiveCacheStats {
    uint64_t hits=0,misses=0,resident=0,limit=0,evictions=0;
};

// A view pins the live generation at open. Concurrent appends cannot
// invalidate its immutable extents. Copies share a synchronized page cache.
class ArchiveView {
    friend class ArchiveSession;
    friend ArchiveStats archive_compact(const ArchiveView&,const fs::path&);
    struct State;
    std::shared_ptr<State> state;
public:
    explicit ArchiveView(const fs::path& path,size_t cacheBytes=4u<<20);
    ArchiveStats stats() const;
    ArchiveCacheStats cache() const;
    std::vector<std::string> names() const;
    bool contains(Text name) const;
    uint64_t size(Text name) const;
    // Offsets and lengths are logical bytes. Reject any out-of-file range.
    void read(Text name,uint64_t offset,char* dst,size_t count) const;
    std::string materialize(Text name) const;
    // Validate the graph header and every live chunk, even if cached.
    void verify() const;
};

// Validate graph structure and consistency with optional profile data.
void validate_archive(const ArchiveView& view);

// Sources describe the complete resulting snapshot. read fills exactly the
// requested logical range or throws. Captures must remain valid until return.
struct ArchiveSource {
    std::string name;
    uint64_t size;
    std::function<void(uint64_t,char*,size_t)> read;
};

// The writer checks the graph header. Callers validate the remaining
// logical contents of each artifact. Zero creates exclusively. A nonzero
// generation publishes only when the destination still holds that revision.
ArchiveStats archive_write(const fs::path& path,std::span<const ArchiveSource> files,uint64_t expected);

// Replace non-overlapping logical byte ranges in existing artifacts. The caller
// owns the bytes until return and maintains graph/index consistency as for
// archive_write. No insertion, truncation or implicit creation is permitted.
struct ArchivePatch {
    Text name;
    uint64_t offset;
    Text bytes;
};

// Publish only on the pinned inode and generation. Validate the resulting
// graph and profile before advancing the root. No-op writes keep the root.
ArchiveStats archive_patch(const fs::path& path,const ArchiveView& pinned,std::span<const ArchivePatch> edits);

// Compact a pinned generation to a new file. Never replace either a live
// archive or an existing destination. Keep the future to overlap other work.
ArchiveStats archive_compact(const ArchiveView& view,const fs::path& target);
ArchiveStats archive_compact(const fs::path& source,const fs::path& target);
std::future<ArchiveStats> archive_compact_async(const fs::path& source,const fs::path& target);

// Check the graph and exact index membership before staging generation 1.
// An unindexed graph may carry standalone docs. Never overwrite another creator.
ArchiveStats archive_create(const fs::path& folder,const fs::path& archive);

// Validate and pin the same input set as archive_create before opening a writer.
// A nonzero expected generation requires an existing matching archive.
ArchiveStats archive_pack(const fs::path& folder,const fs::path& archive,uint64_t expected=0);

// Verify all live references and checksums before publishing a new directory.
ArchiveStats archive_unpack(const fs::path& archive,const fs::path& folder);

// Inspect the current committed snapshot without creating any output files.
ArchiveStats archive_verify(const fs::path& archive);
}
