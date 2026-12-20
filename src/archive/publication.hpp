#pragma once
#include "archive/format.hpp"

namespace ct::archive {
// A committed prefix is immutable apart from the two root slots. Appends
// start at its end. Vacuum replaces the inode and leaves old readers pinned.
class Publication {
    const Handle& file;
    Root root;
    struct stat identity{};
    bool locked=false;

    // Both supported platform families expose nanoseconds, with different
    // stat member names. Ignore access times from our own verification reads.
    static bool modified(const struct stat& a,const struct stat& b) {
        auto changed=[](const timespec& x,const timespec& y) {
            return x.tv_sec!=y.tv_sec || x.tv_nsec!=y.tv_nsec;
        };
#ifdef __APPLE__
        return changed(a.st_mtimespec,b.st_mtimespec) || changed(a.st_ctimespec,b.st_ctimespec);
#else
        return changed(a.st_mtim,b.st_mtim) || changed(a.st_ctim,b.st_ctim);
#endif
    }
public:
    explicit Publication(const Handle& target):file(target) {}
    Publication(const Publication&)=delete;
    Publication& operator=(const Publication&)=delete;

    // Release before destroying the potentially large lookup table. Close
    // remains the fallback on errors, including incomplete construction.
    ~Publication() {
        if (!locked) return;
        while (flock(file.fd,LOCK_UN)!=0 && errno==EINTR) {}
    }

    // Copy the root under a shared lock, then allow both readers and competing
    // writers to proceed while this writer checks the pinned payload.
    Root pin(const fs::path& path,uint64_t expected,Root* previous=nullptr) {
        file.lock(LOCK_SH);
        locked=true;
        identity=file.require_path(path);
        root=current(file,file.size(true),previous);
        if (expected && expected!=root.generation)
            throw std::runtime_error("stale archive generation");
        if (root.generation==UINT64_MAX) throw std::length_error("archive generation limit reached");
        file.lock(LOCK_UN);
        locked=false;
        return root;
    }

    // Reject a different root or an interrupted write before touching the
    // tail. An unchanged root alone cannot exclude an aborted append.
    void acquire(const fs::path& path) {
        file.lock(LOCK_EX);
        locked=true;
        auto now=file.require_path(path);
        if (bytes(current(file,file.size(true)))!=bytes(root))
            throw std::runtime_error("stale archive generation");
        if (identity.st_size!=now.st_size || modified(identity,now))
            throw std::runtime_error("archive changed during verification");
    }
};
}
