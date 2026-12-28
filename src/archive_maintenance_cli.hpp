#pragma once
#include "archive/vacuum.hpp"
#include "input_summary.hpp"
#include <sstream>
#include <iostream>

namespace ct::cli {
// All space counters refer to bytes in the file, not allocated disk blocks.
inline void report_space(const ArchiveSpace& s,bool nested=false,std::ostream& out=std::cout) {
    out << R"({"generation":)" << s.generation << R"(,"fileBytes":)" << s.fileBytes
        << R"(,"liveBytes":)" << s.liveBytes << R"(,"deadBytes":)" << s.deadBytes
        << R"(,"tailBytes":)" << s.tailBytes << R"(,"sharedBytes":)" << s.sharedBytes
        << R"(,"directoryBytes":)" << s.directoryBytes << R"(,"payloadBytes":)" << s.payloadBytes
        << R"(,"gaps":)" << s.gaps << R"(,"largestGapBytes":)" << s.largestGapBytes
        << R"(,"recommended":)" << (s.recommended?"true":"false") << "}";
    if (!nested) out << '\n';
}

inline void report_vacuum(const ArchiveVacuum& v,bool verbose=false,bool analyze=false,
                          std::ostream& out=std::cout) {
    out << R"({"generation":)" << v.generation << R"(,"beforeBytes":)" << v.beforeBytes
        << R"(,"afterBytes":)" << v.afterBytes << R"(,"reclaimedBytes":)" << (v.beforeBytes>v.afterBytes?v.beforeBytes-v.afterBytes:0)
        << R"(,"written":)" << v.written << R"(,"compacted":)" << (v.compacted?"true":"false")
        << R"(,"skipped":)" << (v.compacted?"false":"true")
        << R"(,"directorySyncError":)" << v.directorySyncError;
    if (verbose) {
        out << R"(,"before":)";
        report_space(v.before,true,out);
    }
    if (analyze) {
        out << R"(,"after":)";
        report_space(v.after,true,out);
    }
    out << "}";
}

// Fold only the fixed ASCII vocabulary. Filesystem paths retain their case.
inline bool keyword(Text token,Text upper) {
    if (token.size()!=upper.size()) return false;
    for (size_t i=0;i<token.size();++i) {
        auto c=token[i];
        if (c>='a' && c<='z') c-=32;
        if (c!=upper[i]) return false;
    }
    return true;
}

struct MaintenanceFlags {
    bool full=false,verbose=false,analyze=false;
    // Validate all options before opening a writable archive.
    void add(Text name) {
        while (!name.empty() && (name.front()==' ' || name.front()=='\t')) name.remove_prefix(1);
        while (!name.empty() && (name.back()==' ' || name.back()=='\t')) name.remove_suffix(1);
        if (keyword(name,"FULL") && !full) full=true;
        else if (keyword(name,"ANALYZE") && !analyze) analyze=true;
        else if (keyword(name,"VERBOSE") && !verbose) verbose=true;
        else throw std::invalid_argument("unknown or duplicate VACUUM option");
    }

    // Accept one quoted parenthesized list or separate option words.
    void list(Text values) {
        if (!values.ends_with(')')) throw std::invalid_argument("invalid VACUUM list");
        values=values.substr(1,values.size()-2);
        while (true) {
            auto end=values.find(',');
            add(values.substr(0,end));
            if (end==Text::npos) return;
            values.remove_prefix(end+1);
        }
    }
};

// A successful rewrite replaces the inode even though its logical inputs are unchanged.
inline ArchiveVacuum vacuum_with_inputs(archive::VacuumJob& job) {
    auto inputs=InputSummary::load(job.path,job.root.generation);
    auto reservation=inputs.reserve_update(job.path);
    auto result=job.run();
    if (result.compacted) inputs.save(job.path,result.generation);
    return result;
}

// Pin one generation before loading the companion, including automatic maintenance.
inline ArchiveVacuum vacuum_with_inputs(const fs::path& path,VacuumMode mode,uint64_t expected=0) {
    archive::VacuumJob job(path,mode,expected);
    return vacuum_with_inputs(job);
}

// The newline terminates the status record. A partial write or process death
// cannot be mistaken for a successful publication by a polling client.
inline int vacuum_status(archive::VacuumJob& job,const MaintenanceFlags& flags,archive::Handle& file) {
    ArchiveVacuum result;
    try {
        if (setsid()<0) archive::fail("detach vacuum worker");
        result=vacuum_with_inputs(job);
    } catch (const std::exception& error) {
        file.write(0,R"({"state":"failed","error":)"+quote(error.what())+"}\n");
        return 1;
    }
    std::ostringstream status;
    status << R"({"state":"completed","result":)";
    report_vacuum(result,flags.verbose,flags.analyze,status);
    status << "}\n";
    file.write(0,status.view());
    return 0;
}

// Only the single-threaded CLI forks. Reserve a unique private status file
// before returning the pinned generation and PID to the invoking process.
inline void background_vacuum(archive::VacuumJob& job,const MaintenanceFlags& flags,const fs::path& path) {
    archive::Handle status(path,O_WRONLY|O_CREAT|O_EXCL);
    auto pid=fork();
    if (pid<0) {
        auto error=errno;
        unlink(path.c_str());
        throw std::system_error(error,std::generic_category(),"start vacuum worker");
    }
    if (pid>0) {
        std::cout << R"({"pid":)" << pid << R"(,"generation":)" << job.root.generation << "}\n";
        return;
    }
    // An inherited closed stream may already hold a job descriptor.
    for (int fd:{STDIN_FILENO,STDOUT_FILENO,STDERR_FILENO})
        if (fd!=status.fd && fd!=job.source.fd) close(fd);
    try {
        auto code=vacuum_status(job,flags,status);
        status.finish();
        _exit(code);
    } catch (...) {
        // Never resume the caller or use inherited streams after fork.
        _exit(1);
    }
}

// Capture reports during the operation so concurrent writers cannot change
// the generation described by ANALYZE after the replacement is visible.
inline void maintenance(const std::vector<Text>& args) {
    if (keyword(args[0],"ANALYZE")) {
        if (args.size()!=2) throw std::invalid_argument("expected ANALYZE ARCHIVE");
        return report_space(archive_space(args[1]));
    }
    bool background=args.size()>=4 && args[args.size()-2]=="--background";
    auto file=args.size()-(background ? 3 : 1);
    MaintenanceFlags flags;
    if (file==2 && args[1].starts_with('(')) flags.list(args[1]);
    else for (size_t i=1;i<file;++i) flags.add(args[i]);
    auto mode=flags.full ? VacuumMode::full : VacuumMode::manual;
    if (background) {
        archive::VacuumJob job(args[file],mode);
        return background_vacuum(job,flags,args.back());
    }
    report_vacuum(vacuum_with_inputs(args[file],mode),flags.verbose,flags.analyze);
    std::cout << '\n';
}
}
