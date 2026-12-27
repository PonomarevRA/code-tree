#pragma once
#include "archive.hpp"
#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>

namespace ct::archive {
[[noreturn]] inline void fail(const char* action) {
    throw std::system_error(errno,std::generic_category(),action);
}

// Closing the descriptor also releases the advisory lock. Never follow a
// symlink or block waiting for a reader on an unexpected FIFO.
struct Handle {
    int fd;
    explicit Handle(int value):fd(value) {
        if (fd<0) fail("open archive file");
    }
    Handle(const fs::path& path,int flags):Handle(open(path.c_str(),flags|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK,0600)) {}
    Handle(const Handle&)=delete;
    Handle& operator=(const Handle&)=delete;
    ~Handle() { if (fd>=0) close(fd); }

    // Check delayed write failures before exposing a staging directory.
    void finish() {
        int saved=fd;
        fd=-1;
        if (close(saved)) fail("close restored file");
    }

    // An append would also change all hard links to the same inode.
    uint64_t size(bool writing=false) const {
        struct stat st{};
        if (fstat(fd,&st)) fail("inspect archive file");
        if (!S_ISREG(st.st_mode) || st.st_size<0 || (writing && st.st_nlink!=1))
            throw std::runtime_error("expected a regular archive file");
        return uint64_t(st.st_size);
    }

    // A vacuum may replace the path between open and flock. A writer
    // queued on the retired inode must fail before publishing anything.
    struct stat require_path(const fs::path& path) const {
        struct stat opened{},named{};
        if (fstat(fd,&opened) || lstat(path.c_str(),&named)) fail("check archive identity");
        if (opened.st_nlink!=1 || !S_ISREG(opened.st_mode) ||
            named.st_dev!=opened.st_dev || named.st_ino!=opened.st_ino)
            throw std::runtime_error("archive replaced or multiply linked");
        return opened;
    }

    void lock(int mode) const {
        while (flock(fd,mode)!=0)
            if (errno!=EINTR) fail("lock archive");
    }
    void sync() const {
        if (fsync(fd)) fail("sync archive");
    }

    // Finish interrupted and partial transfers. A short read is corruption.
    void read(uint64_t offset,char* data,size_t bytes) const {
        while (bytes) {
            auto n=pread(fd,data,bytes,offset);
            if (n<0 && errno==EINTR) continue;
            if (n<0) fail("read archive");
            if (!n) throw std::runtime_error("short archive");
            offset+=n;
            data+=n;
            bytes-=n;
        }
    }
    void write(uint64_t offset,Text bytes) const {
        while (!bytes.empty()) {
            auto n=pwrite(fd,bytes.data(),bytes.size(),offset);
            if (n<0 && errno==EINTR) continue;
            if (n<0) fail("write archive");
            if (!n) throw std::runtime_error("short archive write");
            offset+=n;
            bytes.remove_prefix(n);
        }
    }
};

// Keep incomplete output private, on the same filesystem as its destination.
class Stage {
    fs::path path;
public:
    explicit Stage(const fs::path& output) {
        auto parent=output.parent_path();
        if (!parent.empty()) fs::create_directories(parent);
        auto pattern=(parent/".ct-archive-XXXXXX").string();
        if (!mkdtemp(pattern.data())) fail("create archive stage");
        path=pattern;
    }
    Stage(const Stage&)=delete;
    Stage& operator=(const Stage&)=delete;
    ~Stage() {
        std::error_code ignored;
        fs::remove_all(path,ignored);
    }
    fs::path ready() const { return path/"ready"; }

    // Do not replace a file or directory created concurrently during staging.
    void publish(const fs::path& dest) const {
#if defined(__APPLE__)
        if (renamex_np(ready().c_str(),dest.c_str(),RENAME_EXCL)) fail("publish snapshot");
#elif defined(__linux__) && defined(RENAME_NOREPLACE)
        if (renameat2(AT_FDCWD,ready().c_str(),AT_FDCWD,dest.c_str(),RENAME_NOREPLACE))
            fail("publish snapshot");
#else
        if (fs::is_regular_file(ready())) {
            if (link(ready().c_str(),dest.c_str())) fail("publish archive");
            return;
        }
        // A check followed by rename can replace another writer's empty directory.
        throw std::runtime_error("exclusive directory publication unavailable");
#endif
    }
};

// The encoder and the final no-replace operation share a private sibling.
// RAII removes the entire candidate on failure and only its container on success.
template<class Encode>
void publish_directory(const fs::path& destination,Encode&& encode) {
    Stage stage(destination);
    encode(stage.ready());
    stage.publish(destination);
}
}
