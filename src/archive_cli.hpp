#pragma once
#include "archive_session.hpp"
#include "archive_maintenance_cli.hpp"
#include "stream.hpp"
#include <charconv>
#include <cstdlib>
#include <fcntl.h>
#include <iostream>
#include <unistd.h>

namespace ct::cli {
// Count physical archive writes separately from the logical snapshot.
inline void report(const ArchiveStats& s,bool unpacked=false,
                   const ArchiveVacuum* vacuum=nullptr,Text maintenanceError={}) {
    std::cout << R"({"generation":)" << s.generation << R"(,"files":)" << s.files
              << R"(,"bytes":)" << s.bytes << R"(,"written":)" << s.written
              << R"(,"chunks":)" << s.chunks << R"(,"reused":)" << s.reused
              << R"(,"forwarded":)" << s.forwarded
              << R"(,"restoredBytes":)" << (unpacked ? s.bytes : 0);
    if (vacuum) {
        std::cout << R"(,"vacuum":)";
        report_vacuum(*vacuum);
    } else if (!maintenanceError.empty()) {
        std::cout << R"(,"vacuum":{"error":)" << quote(maintenanceError) << "}";
    }
    std::cout << "}\n";
}

inline size_t byte_count(Text input) {
    size_t value=0;
    auto end=input.data()+input.size();
    auto result=std::from_chars(input.data(),end,value);
    if (result.ec!=std::errc{} || result.ptr!=end) throw std::invalid_argument("invalid byte count");
    return value;
}

inline size_t cache_limit() {
    auto value=std::getenv("CT_ARCHIVE_CACHE_BYTES");
    return value ? byte_count(value) : 512u<<10;
}

// A range query reads only its intersecting chunks. Validate the full range
// before emitting any bytes, even for a zero-length request.
inline void range(const ArchiveView& view,Text name,size_t offset,size_t length) {
    auto size=view.size(name);
    if (offset>size || length>size-offset) throw std::invalid_argument("invalid archive range");
    std::array<char,65536> buffer;
    while (length) {
        size_t n=std::min(length,buffer.size());
        view.read(name,offset,buffer.data(),n);
        if (!std::cout.write(buffer.data(),n)) throw std::runtime_error("write archive bytes");
        offset+=n;
        length-=n;
    }
}

// This command runs before worker threads start. Pin the generation before
// returning a PID. Empty status means pending or interrupted, never success.
inline void background(const ArchiveView& view,const fs::path& target,const InputSummary& inputs) {
    if (fs::exists(fs::symlink_status(target))) throw std::invalid_argument("compact destination exists");
    auto status=target.string()+".status";
    int fd=::open(status.c_str(),O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC,0600);
    if (fd<0) throw std::runtime_error("cannot reserve compaction status");
    auto pid=fork();
    if (pid<0) {
        close(fd);
        unlink(status.c_str());
        throw std::runtime_error("cannot start compaction");
    }
    if (pid>0) {
        close(fd);
        std::cout << R"({"pid":)" << pid << R"(,"generation":)" << view.stats().generation << "}\n";
        return;
    }
    setsid();
    // A caller may launch us with stdin already closed. In that case the
    // status file may have acquired descriptor zero.
    for (int stream:{STDIN_FILENO,STDOUT_FILENO,STDERR_FILENO})
        if (stream!=fd) close(stream);
    bool success=false;
    try {
        auto published=archive_compact(view,target);
        inputs.save(target,published.generation);
        success=true;
    } catch (...) {}
    Text state=success ? "completed\n" : "failed\n";
    auto written=::write(fd,state.data(),state.size());
    close(fd);
    _exit(success && written==ssize_t(state.size()) ? 0 : 1);
}

// Drop the old mapping and dirty pages before an optional rewrite so
// maintenance never has to retain both generations of the working set.
inline ArchiveStats apply_update(const fs::path& path,const Languages* languages) {
    ArchiveView view(path,cache_limit());
    ArchiveSession session(&view,path);
    Options options;
    options.previous=path;
    options.languages=languages;
    auto inputs=InputSummary::load(path,view.stats().generation);
    options.inputs=&inputs;
    stream(std::cin,session.next(),options);
    auto reservation=inputs.reserve_update(path);
    auto published=session.publish(path);
    inputs.save(path,published.generation,reservation && !published.written);
    return published;
}

// An update reads the pinned base and publishes the overlay only if the
// generation still matches under the writer lock.
inline void archive_command(const std::vector<Text>& args,const Languages* languages=nullptr) {
    auto cmd=args[0];
    fs::path path=args[1];
    if (cmd=="archive-read" && args.size()==5)
        return range(ArchiveView(path,cache_limit()),args[2],byte_count(args[3]),byte_count(args[4]));
    if (cmd=="archive-compact" && args.size()==4 && args[3]=="--background") {
        ArchiveView view(path,cache_limit());
        return background(view,args[2],InputSummary::load(path,view.stats().generation));
    }
    if (cmd=="archive-space" && args.size()==2) return report_space(archive_space(path));
    if (cmd=="archive-vacuum" && (args.size()==2 || (args.size()==3 && args[2]=="--auto"))) {
        report_vacuum(vacuum_with_inputs(path,args.size()==3?VacuumMode::automatic:VacuumMode::manual));
        std::cout << '\n';
        return;
    }
    if (cmd=="archive-vacuum" || cmd=="archive-space") throw std::invalid_argument("invalid archive arguments");
    bool automatic=cmd=="archive-update" && args.size()==3 && args[2]=="--autovacuum";
    bool single=cmd=="archive-verify" || cmd=="archive-update";
    if ((!automatic && args.size()!=(single?2u:3u)) || cmd=="archive-read") throw std::invalid_argument("invalid archive arguments");
    if (cmd=="pack") {
        auto inputs=InputSummary::load(path);
        auto reservation=InputSummary::reserve_pack(args[2]);
        auto published=archive_pack(path,args[2]);
        inputs.save(args[2],published.generation,reservation && !published.written);
        return report(published);
    }
    if (cmd=="unpack") {
        auto published=archive_unpack(path,args[2]);
        InputSummary::load(path,published.generation).save(args[2]);
        return report(published,true);
    }
    if (cmd=="archive-verify") return report(archive_verify(path));
    if (cmd=="archive-compact") {
        ArchiveView view(path,cache_limit());
        auto inputs=InputSummary::load(path,view.stats().generation);
        auto published=archive_compact(view,args[2]);
        inputs.save(args[2],published.generation);
        return report(published);
    }
    auto update=apply_update(path,languages);
    if (!automatic) return report(update);
    // A failed maintenance pass must not cause the client to replay a
    // successfully committed stream, especially one containing deletions.
    ArchiveVacuum vacuum;
    try {
        vacuum=vacuum_with_inputs(path,VacuumMode::automatic,update.generation);
    } catch (const std::exception& error) {
        return report(update,false,nullptr,error.what());
    }
    update.generation=vacuum.generation;
    report(update,false,&vacuum);
}
}
