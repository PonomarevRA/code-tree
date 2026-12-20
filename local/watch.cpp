#include "watch.hpp"
#include <cerrno>
#include <system_error>

#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#else
#include <poll.h>
#include <unistd.h>
#ifdef __APPLE__
#include <CoreServices/CoreServices.h>
#include <dispatch/dispatch.h>
#include <fcntl.h>
#elif defined(__linux__)
#include "changes.hpp"
#include <sys/inotify.h>
#endif
#endif

namespace ct::local {
namespace {
// A network filesystem or an exhausted event queue can lose changes.
// Reconcile periodically even when a registration appeared successful.
constexpr int pollMs=250,reconcileMs=4000;
}

#ifdef _WIN32
// Own the buffer and OVERLAPPED until cancellation or completion has been
// acknowledged. Closing the handle alone can leave a write in flight.
struct Watch::Native {
    static constexpr auto name="ReadDirectoryChangesW";
    HANDLE directory=INVALID_HANDLE_VALUE;
    OVERLAPPED request{};
    alignas(DWORD) unsigned char buffer[32768]{};
    bool armed=false;

    // Watch the entire subtree. A zero-byte completion also requires a scan.
    bool arm() {
        constexpr DWORD filter=FILE_NOTIFY_CHANGE_FILE_NAME|FILE_NOTIFY_CHANGE_DIR_NAME|
            FILE_NOTIFY_CHANGE_LAST_WRITE|FILE_NOTIFY_CHANGE_SIZE|FILE_NOTIFY_CHANGE_ATTRIBUTES;
        ResetEvent(request.hEvent);
        armed=ReadDirectoryChangesW(directory,buffer,sizeof buffer,TRUE,filter,nullptr,&request,nullptr)!=FALSE;
        return armed;
    }

    bool open(const std::filesystem::path& root,const Inventory&) {
        directory=CreateFileW(root.c_str(),FILE_LIST_DIRECTORY,
            FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,nullptr,OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS|FILE_FLAG_OVERLAPPED|FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
        if (directory==INVALID_HANDLE_VALUE) return false;
        request.hEvent=CreateEventW(nullptr,TRUE,FALSE,nullptr);
        return request.hEvent && arm();
    }

    // Re-arm before reconciliation to cover writes during the scan.
    bool consume() {
        DWORD size=0;
        auto ok=GetOverlappedResult(directory,&request,&size,TRUE);
        armed=false;
        return ok && arm();
    }

    ~Native() {
        if (armed) {
            CancelIoEx(directory,&request);
            DWORD ignored=0;
            GetOverlappedResult(directory,&request,&ignored,TRUE);
        }
        if (request.hEvent) CloseHandle(request.hEvent);
        if (directory!=INVALID_HANDLE_VALUE) CloseHandle(directory);
    }
};

// A redirected pipe is not a reliable waitable handle. Check bytes and
// disconnect explicitly while waiting on the directory event in short slices.
static bool commandReady() {
    HANDLE input=GetStdHandle(STD_INPUT_HANDLE);
    if (GetFileType(input)==FILE_TYPE_PIPE) {
        DWORD available=0;
        return !PeekNamedPipe(input,nullptr,0,nullptr,&available,nullptr) || available;
    }
    return WaitForSingleObject(input,0)!=WAIT_TIMEOUT;
}

Wake Watch::wait() {
    auto deadline=GetTickCount64()+(native?reconcileMs:pollMs);
    for (;;) {
        if (commandReady()) return Wake::cancelled;
        auto now=GetTickCount64();
        if (now>=deadline) return Wake::timer;
        DWORD delay=static_cast<DWORD>(deadline-now);
        if (delay>50) delay=50;
        if (!native) {
            Sleep(delay);
            continue;
        }
        auto result=WaitForSingleObject(native->request.hEvent,delay);
        if (result==WAIT_TIMEOUT) continue;
        if (result!=WAIT_OBJECT_0 || !native->consume()) native.reset();
        return Wake::notification;
    }
}
#else
struct Watch::Native {
    int fd=-1;
#ifdef __APPLE__
    static constexpr auto name="fsevents";
    int writer=-1;
    dispatch_queue_t queue=nullptr;
    FSEventStreamRef stream=nullptr;
    bool started=false;

    // A nonblocking byte signals any batch, including dropped events. When
    // the pipe is full the pending bytes already guarantee a wake-up.
    static void signal(ConstFSEventStreamRef,void* context,size_t,void*,
                       const FSEventStreamEventFlags[],const FSEventStreamEventId[]) {
        auto self=static_cast<Native*>(context);
        while (::write(self->writer,"!",1)<0 && errno==EINTR) {}
    }

    // Register before checking the snapshot. Changes between two watch
    // requests are picked up by that initial metadata comparison.
    bool open(const std::filesystem::path& root,const Inventory&) {
        std::error_code error;
        auto absolute=std::filesystem::canonical(root,error);
        int ends[2];
        if (error || ::pipe(ends)<0) return false;
        fd=ends[0];
        writer=ends[1];
        for (int endpoint:ends)
            if (fcntl(endpoint,F_SETFL,O_NONBLOCK)<0 || fcntl(endpoint,F_SETFD,FD_CLOEXEC)<0) return false;
        queue=dispatch_queue_create("code-tree.watch",DISPATCH_QUEUE_SERIAL);
        if (!queue) return false;
        CFStringRef path=CFStringCreateWithFileSystemRepresentation(nullptr,absolute.c_str());
        if (!path) return false;
        const void* entries[]={path};
        auto paths=CFArrayCreate(nullptr,entries,1,&kCFTypeArrayCallBacks);
        CFRelease(path);
        if (!paths) return false;
        FSEventStreamContext context{0,this,nullptr,nullptr,nullptr};
        stream=FSEventStreamCreate(nullptr,signal,&context,paths,kFSEventStreamEventIdSinceNow,
            0.06,kFSEventStreamCreateFlagFileEvents|kFSEventStreamCreateFlagWatchRoot);
        CFRelease(paths);
        if (!stream) return false;
        FSEventStreamSetDispatchQueue(stream,queue);
        started=FSEventStreamStart(stream);
        return started;
    }

    // Drain callbacks before freeing their context or closing either pipe end.
    ~Native() {
        if (stream) {
            if (started) FSEventStreamStop(stream);
            FSEventStreamInvalidate(stream);
            dispatch_sync_f(queue,nullptr,[](void*){});
            FSEventStreamRelease(stream);
        }
        if (queue) dispatch_release(queue);
        if (writer>=0) ::close(writer);
        if (fd>=0) ::close(fd);
    }
#elif defined(__linux__)
    static constexpr auto name="inotify";

    // A partial registration would silently miss a subtree. Discard all
    // descriptors on failure and use the ordinary metadata fallback.
    bool open(const std::filesystem::path& root,const Inventory& base) {
        fd=inotify_init1(IN_CLOEXEC|IN_NONBLOCK);
        if (fd<0) return false;
        // Use close-write rather than modify so a writer has finished its
        // in-place update before we ask the scanner to read the file.
        constexpr auto mask=IN_ONLYDIR|IN_DONT_FOLLOW|IN_ATTRIB|IN_CLOSE_WRITE|IN_CREATE|IN_DELETE|
                            IN_MOVED_TO|IN_MOVED_FROM|IN_DELETE_SELF|IN_MOVE_SELF;
        for (auto& [key,stamp]:base.directories) {
            auto path=key.empty()?root:root/key;
            if (inotify_add_watch(fd,path.c_str(),mask)<0) return false;
        }
        return !base.directories.empty();
    }

    ~Native() { if (fd>=0) ::close(fd); }
#else
    static constexpr auto name="poll";
    bool open(const std::filesystem::path&,const Inventory&) { return false; }
#endif
};

// Bound reads even under a continuous event storm. The inventory reconciles
// the whole batch, so no filename from an untrusted event enters the graph.
Wake Watch::wait() {
    pollfd fds[]={{STDIN_FILENO,POLLIN,0},{native?native->fd:-1,POLLIN,0}};
    int result=::poll(fds,2,native?reconcileMs:pollMs);
    if (result<0 && errno!=EINTR)
        throw std::system_error(errno,std::generic_category(),"watch");
    if (result<=0) return Wake::timer;
    if (fds[0].revents) return Wake::cancelled;
    char buffer[16384];
    if (!(fds[1].revents&POLLIN) || ::read(fds[1].fd,buffer,sizeof buffer)<=0)
        native.reset();
    return Wake::notification;
}
#endif

// Registration failures must preserve the portable watch contract.
Watch::Watch(const std::filesystem::path& root,const Inventory& base,bool pollOnly) {
    if (pollOnly) return;
    auto backend=std::make_unique<Native>();
    if (backend->open(root,base)) native=std::move(backend);
}

Watch::~Watch()=default;
const char* Watch::backend() const { return native?Native::name:"poll"; }
}
