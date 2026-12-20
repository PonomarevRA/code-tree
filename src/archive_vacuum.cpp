#include "archive/vacuum.hpp"
#include <algorithm>

namespace ct::archive {
namespace {
// Account for the latest generation only. A range outside its manifest
// can still belong to a pinned reader, so gaps are never allocation hints.
void gap(ArchiveSpace& space,uint64_t length) {
    if (!length) return;
    ++space.gaps;
    space.largestGapBytes=std::max(space.largestGapBytes,length);
}

// Count a shared frame once even if used by multiple artifacts. Deduplicate
// by physical offset and check the full descriptors before accepting aliases.
ArchiveSpace measure(const Handle& file,const Root& root,uint64_t size) {
    ArchiveSpace result{root.generation,size};
    result.tailBytes=size-root.offset-root.length;
    result.directoryBytes=root.length;
    std::vector<Chunk> extents,pages;
    auto length=root.directoryBytes?root.directoryBytes:root.length;
    extents.reserve(length/sizeof(Chunk));
    visit_refs(file,root,[](Id,Id){},[&](const Chunk& ref){ extents.push_back(ref); },&pages);
    auto byOffset=[](const Chunk& a,const Chunk& b){return a.offset<b.offset;};
    std::sort(extents.begin(),extents.end(),byOffset);
    std::sort(pages.begin(),pages.end(),byOffset);

    // Merge two sorted streams. Payload wins a tie with a directory page.
    uint64_t cursor=header;
    Chunk previous{};
    auto payload=extents.begin(),page=pages.begin();
    while (payload!=extents.end() || page!=pages.end()) {
        bool data=page==pages.end() || (payload!=extents.end() && payload->offset<=page->offset);
        const auto& ref=data?*payload++:*page++;
        if (ref.offset<cursor) {
            if (bytes(previous)!=bytes(ref)) throw std::runtime_error("conflicting archive extents");
            result.sharedBytes+=ref.stored;
            continue;
        }
        gap(result,ref.offset-cursor);
        (data?result.payloadBytes:result.directoryBytes)+=ref.stored;
        cursor=ref.offset+ref.stored;
        previous=ref;
    }
    gap(result,root.offset-cursor);
    gap(result,result.tailBytes);
    result.liveBytes=header+result.payloadBytes+result.directoryBytes;
    result.deadBytes=size-result.liveBytes;
    result.recommended=result.deadBytes>=64*1024 && result.deadBytes>=(size+3)/4;
    return result;
}

// FULL walks logical ranges through the standard encoder, ignoring the
// original frame boundaries and compression choices. No source tree required.
ArchiveStats repack(const ArchiveView& view,const fs::path& target) {
    validate_archive(view);
    std::vector<ArchiveSource> sources;
    for (auto& name:view.names()) {
        sources.push_back({name,view.size(name),[&view,name](uint64_t offset,char* data,size_t count) {
            view.read(name,offset,data,count);
        }});
    }
    return archive_write(target,sources,0);
}

// Preserve a fallback slot without retaining the old payload. Both roots
// reference the same compacted data. The next append rotates as usual.
void stamp(const Handle& staged,uint64_t generation) {
    auto root=current(staged,staged.size(true));
    for (auto number:{generation,generation+1}) {
        root.generation=number;
        root.check=checksum(root);
        staged.write(((number-1)%2)*sizeof(Root),bytes(root));
    }
    staged.sync();
}

// The slow copy is optimistic. Only the final identity check, permission
// transfer and rename exclude concurrent appenders on the original inode.
int replace(const fs::path& path,const Handle& source,const Root& pinned,
             const Stage& stage,const Handle& staged) {
    auto parent=path.has_parent_path()?path.parent_path():fs::path(".");
    // Follow parent aliases such as macOS /tmp, never the archive itself.
    Handle directory(::open(parent.c_str(),O_RDONLY|O_CLOEXEC|O_DIRECTORY));
    source.lock(LOCK_EX);
    auto original=source.require_path(path);
    if (bytes(current(source,source.size(true)))!=bytes(pinned))
        throw std::runtime_error("stale archive generation");
    auto copy=staged.require_path(stage.ready());
    if (copy.st_uid!=original.st_uid || copy.st_gid!=original.st_gid) {
        if (fchown(staged.fd,original.st_uid,original.st_gid)) fail("preserve archive ownership");
    }
    if (fchmod(staged.fd,original.st_mode&0777)) fail("preserve archive permissions");
    staged.sync();
    if (rename(stage.ready().c_str(),path.c_str())) fail("replace archive");
    // Readers holding the old inode keep it alive until their last munmap.
    // The path is already published. A directory sync failure affects
    // crash durability, not the observed generation or stream outcome.
    while (::fsync(directory.fd))
        if (errno!=EINTR) return errno;
    return 0;
}
}
}

namespace ct {
ArchiveSpace archive_space(const fs::path& path) {
    archive::Handle file(path,O_RDONLY);
    file.lock(LOCK_SH);
    auto size=file.size();
    auto root=archive::current(file,size);
    file.lock(LOCK_UN);
    return archive::measure(file,root,size);
}

// The foreground only reads the two root slots. Published extents are
// immutable, so the worker can measure and copy without blocking appends.
archive::VacuumJob::VacuumJob(const fs::path& file,VacuumMode requested,uint64_t expected)
    :path(file),source(path,O_RDWR),mode(requested) {
    source.lock(LOCK_SH);
    source.require_path(path);
    size=source.size(true);
    root=current(source,size);
    if (expected && expected!=root.generation) throw std::runtime_error("stale archive generation");
    source.lock(LOCK_UN);
}

// A skipped policy check only reads metadata. Explicit maintenance validates
// live payload even for a clean archive. Only FULL forces a rewrite.
ArchiveVacuum archive::VacuumJob::run() {
    auto space=measure(source,root,size);
    ArchiveVacuum result{root.generation,size,size};
    result.before=result.after=space;
    bool full=mode==VacuumMode::full;
    if (mode==VacuumMode::automatic && !space.recommended) return result;
    ArchiveView view(path,0);
    if (view.stats().generation!=root.generation) throw std::runtime_error("stale archive generation");
    if (!full && !space.deadBytes) {
        view.verify();
        validate_archive(view);
        return result;
    }
    if (root.generation==UINT64_MAX) throw std::length_error("archive generation limit reached");
    archive::Stage stage(path);
    auto stats=full ? archive::repack(view,stage.ready()) : archive_compact(view,stage.ready());
    result.written=stats.written;
    archive::Handle staged(stage.ready(),O_RDWR);
    auto compactSize=staged.size(true);
    if (!full && compactSize>=size) return result;
    archive::stamp(staged,root.generation);
    result.written+=archive::header;
    archive_verify(stage.ready());
    result.after=archive_space(stage.ready());
    result.directorySyncError=archive::replace(path,source,root,stage,staged);
    result.compacted=true;
    ++result.generation;
    result.afterBytes=compactSize;
    return result;
}

ArchiveVacuum archive_vacuum(const fs::path& path,VacuumMode mode,uint64_t expected) {
    return archive::VacuumJob(path,mode,expected).run();
}

// The worker releases its exclusive lock on return even if the caller keeps
// the completed future alive. Pin an absolute path before the caller can chdir.
std::future<ArchiveVacuum> archive_vacuum_async(const fs::path& path,VacuumMode mode,uint64_t expected) {
    auto job=std::make_unique<archive::VacuumJob>(fs::absolute(path),mode,expected);
    return std::async(std::launch::async,[](std::unique_ptr<archive::VacuumJob> work) {
        return work->run();
    },std::move(job));
}
}
