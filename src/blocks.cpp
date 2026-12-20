#include "blocks.hpp"
#include "archive_session.hpp"
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <stdexcept>
#include <system_error>
#include <unistd.h>
#include <sys/stat.h>
#ifdef __APPLE__
#include <sys/clonefile.h>
#elif defined(__linux__)
#include <sys/ioctl.h>
#include <linux/fs.h>
#endif

namespace ct {
namespace {
// Create exclusively even when the filesystem cannot share extents. Never
// copy a base onto a pre-existing file or open the original for writing.
int destination(const std::filesystem::path& target,const std::filesystem::path& base,bool& cloned) {
#ifdef __APPLE__
    if (!base.empty() && clonefile(base.c_str(),target.c_str(),CLONE_NOFOLLOW)==0) {
        // APFS also clones permissions. Change only the new regular file
        // inside our private stage, including when the base was read-only.
        int copy=open(target.c_str(),O_RDONLY|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC);
        if (copy>=0) {
            struct stat info{};
            bool ready=fstat(copy,&info)==0 && S_ISREG(info.st_mode) &&
                       ((info.st_mode&07777)==0600 || fchmod(copy,0600)==0);
            close(copy);
            if (ready) {
                int writable=open(target.c_str(),O_RDWR|O_NOFOLLOW|O_CLOEXEC);
                if (writable>=0) {
                    cloned=true;
                    return writable;
                }
            }
        }
        if (unlink(target.c_str())) return -1;
    }
#endif
    int fd=open(target.c_str(),O_CREAT|O_EXCL|O_RDWR|O_CLOEXEC,0600);
#if defined(__linux__) && defined(FICLONE)
    if (fd>=0 && !base.empty()) {
        int input=open(base.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
        if (input>=0) {
            cloned=ioctl(fd,FICLONE,input)==0;
            close(input);
        }
    }
#else
    (void)base;
    (void)cloned;
#endif
    return fd;
}

// Always compare to the cloned file descriptor, not to a reopened base.
// Short reads are possible when a new revision grows beyond the old EOF.
size_t read_previous(int fd,size_t offset,char* buffer,size_t length) {
    size_t done=0;
    while (done<length) {
        auto count=pread(fd,buffer+done,length-done,offset+done);
        if (count<0 && errno==EINTR) continue;
        if (count<0) throw std::system_error(errno,std::generic_category(),"read base pages");
        if (!count) break;
        done+=count;
    }
    return done;
}

// Finish partial writes before accounting for the logical 4 KiB pages.
void write_span(int fd,size_t offset,const char* data,size_t length) {
    size_t done=0;
    while (done<length) {
        auto count=pwrite(fd,data+done,length-done,offset+done);
        if (count<0 && errno==EINTR) continue;
        if (count<=0) throw std::system_error(count<0?errno:EIO,std::generic_category(),"write pages");
        done+=count;
    }
}

// Use one bounded comparison buffer for contiguous mapped runs. Equal
// pages need no scalar scan. Trim only dirty pages to keep I/O stats exact.
template<size_t Page,size_t N>
void batch(int fd,WriteStats& stats,size_t offset,const char* data,size_t length) {
    if (!stats.cloned) {
        write_span(fd,offset,data,length);
        stats.written+=length;
        stats.blocks+=(length+Page-1)/Page;
        return;
    }
    char previous[N];
    auto available=read_previous(fd,offset,previous,length);
    if (available==length && !std::memcmp(previous,data,length)) return;
    for (size_t pos=0;pos<length;pos+=Page) {
        size_t begin=pos,end=std::min(pos+Page,length);
        if (end<=available && !std::memcmp(previous+pos,data+pos,end-pos)) continue;
        while (begin<end && begin<available && previous[begin]==data[begin]) ++begin;
        if (end<=available)
            while (end>begin && previous[end-1]==data[end-1]) --end;
        write_span(fd,offset+begin,data+begin,end-begin);
        stats.written+=end-begin;
        ++stats.blocks;
    }
}
}

BlockWriter::BlockWriter(const std::filesystem::path& target,const std::filesystem::path& base) {
    overlay=ArchiveSession::start(target);
    if (overlay) return;
    fd=destination(target,base,stats.cloned);
    if (fd<0) throw std::system_error(errno,std::generic_category(),"open new snapshot");
}
BlockWriter::~BlockWriter() {
    if (fd>=0) close(fd);
}

// Compare bytes directly, including the final short page. No hash collision
// can cause us to leave stale bytes in the newly published graph.
void BlockWriter::flush(size_t offset,const Page& data,size_t length) {
    batch<page,page>(fd,stats,offset,data.data(),length);
}

// Coalesce arbitrary chunks from the encoders at absolute page boundaries.
void BlockWriter::write(const char* data,size_t length) {
    if (overlay) return overlay->append(data,length);
    while (length) {
        size_t pos=stats.size%page;
        // First page remains deferred for the header checksum. Pass large
        // aligned spans directly through instead of copying to tail.
        if (stats.size && !pos && length>=page) {
            constexpr size_t window=page*8;
            auto bytes=std::min(window,length-length%page);
            batch<page,window>(fd,stats,stats.size,data,bytes);
            stats.size+=bytes;
            data+=bytes;
            length-=bytes;
            continue;
        }
        auto n=std::min(page-pos,length);
        auto& buffer=stats.size<page ? first : tail;
        std::memcpy(buffer.data()+pos,data,n);
        stats.size+=n;
        data+=n;
        length-=n;
        if (pos+n==page && stats.size>page) flush(stats.size-page,tail,page);
    }
}

// Truncate a shrinking clone only after the last comparison. Check close
// before the staging directory can be renamed into public view.
WriteStats BlockWriter::finish(std::string_view header) {
    if (overlay) return overlay->finish(header);
    auto initial=std::min(page,stats.size);
    if (header.size()>initial) throw std::logic_error("invalid snapshot header");
    if (!header.empty()) std::memcpy(first.data(),header.data(),header.size());
    if (initial) flush(0,first,initial);
    size_t left=stats.size%page;
    if (stats.size>page && left) flush(stats.size-left,tail,left);
    // pwrite has already extended growing files. Avoid touching metadata on
    // equal-length clones, including revisions with no modified pages.
    struct stat info{};
    if (fstat(fd,&info)) throw std::system_error(errno,std::generic_category(),"stat snapshot");
    if (info.st_size!=off_t(stats.size) && ftruncate(fd,stats.size))
        throw std::system_error(errno,std::generic_category(),"resize snapshot");
    int file=fd;
    fd=-1;
    if (close(file)) throw std::system_error(errno,std::generic_category(),"close snapshot");
    return stats;
}
}
