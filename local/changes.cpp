#include "changes.hpp"
#include "projects.hpp"
#include <algorithm>
#include <cerrno>
#include <optional>

namespace ct::local {
namespace {
// Inspect the link itself. A changed parent forces rediscovery before
// checking any child, including when a directory became a symlink.
std::optional<Stamp> stamp(const fs::path& path,bool directory) {
    struct stat s{};
    if (::lstat(path.c_str(),&s)<0) {
        if (errno==ENOENT || errno==ENOTDIR) return {};
        throw std::system_error(errno,std::generic_category(),path.string());
    }
    if (directory?!S_ISDIR(s.st_mode):!S_ISREG(s.st_mode)) return {};
#ifdef __APPLE__
    auto m=s.st_mtimespec,c=s.st_ctimespec;
#else
    auto m=s.st_mtim,c=s.st_ctim;
#endif
    return Stamp{s.st_dev,s.st_ino,s.st_size,m.tv_sec,c.tv_sec,m.tv_nsec,c.tv_nsec};
}

// Discovery must fail atomically if an entry vanishes mid-walk.
Stamp required(const fs::path& path,bool directory) {
    auto s=stamp(path,directory);
    if (!s) throw std::runtime_error("source changed during discovery: "+path.string());
    return *s;
}

bool project(const std::string& name) { return !project_provider(name).empty(); }
}

// Track directories only where the native filter permits recursion. Rejected
// templates and oversized input can enter the index after a content edit.
void Changes::discover() {
    walked=true;
    current={};
    current.directories.emplace("",required(root,true));
    for (fs::recursive_directory_iterator it(root),end;it!=end;++it) {
        auto& path=it->path();
        if (it->is_symlink()) continue;
        bool take=source_entry(it,true,infer,languages);
        auto key=path.lexically_relative(root).generic_string();
        if (it->is_directory()) {
            if (it.recursion_pending()) current.directories.emplace(key,required(path,true));
        } else if (take) current.files.emplace(key,required(path,false));
        else if (it->is_regular_file() && (key.ends_with(".in") || ((infer || languages) && it->file_size()>(16u<<20))))
            current.probes.emplace(key,required(path,false));
    }
}

// Idle watch polls need no copy of the inventory or per-file change list.
// Check parents first so a replaced directory cannot redirect child reads.
bool pending(const fs::path& root,const Inventory& base) {
    for (auto& [name,old]:base.directories)
        if (stamp(name.empty()?root:root/name,true)!=old) return true;
    for (auto entries:{&base.files,&base.probes})
        for (auto& [name,old]:*entries)
            if (stamp(root/name,false)!=old) return true;
    return false;
}

// The common path needs metadata only. No iterator or source read is
// required for stable directory membership and unchanged candidates.
bool Changes::check() {
    for (auto& [name,old]:base.directories)
        if (stamp(name.empty()?root:root/name,true)!=old) return false;
    for (auto& [name,old]:base.probes)
        if (stamp(root/name,false)!=old) return false;
    current=base;
    for (auto& [name,record]:current.files) {
        auto now=stamp(root/name,false);
        if (!now || (*now!=record && (name.ends_with(".in") || ((infer || languages) && now->size>(16<<20))))) return false;
        record=*now;
    }
    return true;
}

// Replay project settings first. Any settings edit may change inherited
// defines or aliases in an otherwise untouched file. Ingest verifies them.
void Changes::plan(bool full) {
    current.indexed=base.indexed;
    for (auto& name:base.indexed) {
        if (current.files.contains(name)) continue;
        removed.push_back(name);
        current.indexed.erase(name);
        if (project(name)) full=true;
    }
    for (auto& [name,info]:current.files) {
        auto old=base.files.find(name);
        if (old!=base.files.end() && old->second==info) continue;
        if (project(name)) { full=true; break; }
        put.push_back(name);
    }
    if (full) {
        put.clear();
        for (auto& [name,info]:current.files) if (project(name)) put.push_back(name);
        for (auto& [name,info]:current.files) if (!project(name)) put.push_back(name);
    }
}

Changes::Changes(const fs::path& dir,const Inventory& previous,bool unknown,bool full,const Languages* registry)
    :root(dir),base(previous),infer(unknown),languages(registry) {
    if (full || base.directories.empty() || !check()) discover();
    plan(full || base.directories.empty());
}

// A binary replacement removes its previous source. Candidate stamps remain
// so that conversion back to text is detected without a directory walk.
bool Changes::next(Change& item) {
    if (drop<removed.size()) {
        item={{removed[drop++],{}},true};
        return true;
    }
    while (read<put.size()) {
        auto& name=put[read++];
        item={read_source(root,name),false};
        ++reads;
        bytes+=item.file.text.size();
        if (stamp(root/name,false)!=current.files.at(name))
            throw std::runtime_error("source changed while reading: "+name);
        if (infer && !text_candidate(item.file)) {
            current.indexed.erase(name);
            if (!base.indexed.contains(name)) continue;
            item.file.text.clear();
            item.remove=true;
        } else current.indexed.insert(name);
        return true;
    }
    return false;
}
}
