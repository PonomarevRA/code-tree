// Deterministically interleave archive writers around the preflight boundary.
// The Python harness supplies disposable copies of a verified generation.
#include "archive/publication.hpp"
#include <chrono>
#include <iostream>

namespace {
using namespace ct;
using namespace ct::archive;

void require(bool condition,const char* message) {
    if (!condition) throw std::runtime_error(message);
}

// A second independently opened descriptor must be able to write during
// preflight. Once acquired, LOCK_EX must cover publication, then be released.
void check_lock(const fs::path& path) {
    Handle target(path,O_RDWR),other(path,O_RDONLY);
    {
        Publication writer(target);
        writer.pin(path,1);
        other.lock(LOCK_EX|LOCK_NB);
        other.lock(LOCK_UN);
        writer.acquire(path);
        require(flock(other.fd,LOCK_SH|LOCK_NB)<0 && errno==EWOULDBLOCK,"writer not exclusive");
    }
    other.lock(LOCK_SH|LOCK_NB);
}

// The action runs without a cooperating writer lock held by the first
// descriptor. No sleeps or process scheduling assumptions are involved.
template<class Action>
void conflict(const fs::path& path,Text error,Action action) {
    Handle target(path,O_RDWR);
    {
        Publication writer(target);
        auto root=writer.pin(path,1);
        {
            Handle other(path,O_RDWR);
            other.lock(LOCK_EX|LOCK_NB);
            action(other,root);
        }
        try {
            writer.acquire(path);
            throw std::logic_error("stale writer accepted");
        } catch (const std::runtime_error& e) {
            if (Text(e.what()).find(error)==Text::npos) throw;
        }
    }
    // Stale publication must release the old lock even with target still open.
    Handle check(path,O_RDONLY);
    check.lock(LOCK_EX|LOCK_NB);
}

// Advance the generation using a checksum-valid root referencing the same
// directory. An unchanged size cannot stand in for a root comparison.
void advance(const Handle& file,Root root) {
    ++root.generation;
    root.check=checksum(root);
    file.write(sizeof(Root),bytes(root));
}

// Simulate an interrupted append that didn't publish a root.
void append_tail(const Handle& file,Root) {
    file.write(file.size(),"partial");
}

// Keep size and generation unchanged. Give coarse-resolution filesystems
// a deterministic older timestamp so the metadata guard is exercised.
void damage(const Handle& file,Root) {
    char c;
    file.read(header,&c,1);
    c^=1;
    file.write(header,{&c,1});
    timespec times[2]={{0,UTIME_OMIT},{1,0}};
    if (futimens(file.fd,times)) fail("set modification time");
}

// Retain the old descriptor through replacement to rule out an inode ABA.
void check_conflicts(const fs::path& original) {
    auto make=[&](const char* name) {
        auto path=original.parent_path()/name;
        fs::copy_file(original,path);
        return path;
    };
    auto changed=make("changed.cta");
    conflict(changed,"stale archive generation",advance);
    require(archive_verify(changed).generation==2,"winner was lost");
    auto tail=make("tail.cta");
    conflict(tail,"changed during verification",append_tail);
    require(archive_verify(tail).generation==1,"tail advanced root");
    conflict(make("damaged.cta"),"changed during verification",damage);
    auto replaced=make("replaced.cta");
    conflict(replaced,"archive replaced",[&](const Handle&,Root) {
        fs::rename(make("new.cta"),replaced);
    });
    require(archive_verify(replaced).generation==1,"replacement was lost");
}

// In this isolated helper, the only other thread opens the destination
// after preflight. POSIX open and dup both use the lowest free descriptor.
// Holding LOCK_EX keeps that descriptor open until the rename is complete.
void replace_input(const fs::path& path,const fs::path& folder,const fs::path& replacement) {
    using namespace std::chrono_literals;
    std::future<ArchiveStats> writer;
    {
        Handle guard(path,O_RDONLY);
        guard.lock(LOCK_EX);
        auto target=guard.require_path(path);
        int probe=dup(guard.fd);
        if (probe<0) fail("reserve descriptor");
        close(probe);
        writer=std::async(std::launch::async,[&]{ return archive_pack(folder,path,1); });
        const auto deadline=std::chrono::steady_clock::now()+5s;
        struct stat opened{};
        while (fstat(probe,&opened) || opened.st_dev!=target.st_dev || opened.st_ino!=target.st_ino) {
            require(std::chrono::steady_clock::now()<deadline,"writer did not reach the archive lock");
            if (writer.wait_for(1ms)==std::future_status::ready) {
                (void)writer.get();
                throw std::runtime_error("writer bypassed archive lock");
            }
        }
        fs::rename(folder,folder.string()+".old");
        fs::rename(replacement,folder);
    }
    auto result=writer.get();
    require(!result.written && result.generation==1,"reopened input after validation");
}
}

int main(int argc,char** argv) {
    try {
        if (argc==4) {
            replace_input(argv[1],argv[2],argv[3]);
            return 0;
        }
        require(argc==2,"expected test archive");
        check_lock(argv[1]);
        check_conflicts(argv[1]);
    } catch (const std::exception& e) {
        std::cerr<<e.what()<<'\n';
        return 1;
    }
}
