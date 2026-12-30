#pragma once
#include "header_flags.hpp"
#include "fact_store.hpp"
#include <optional>

namespace ct::pipeline {
// Only rejected units can be replayed. Keep their original buffers in
// bounded memory until the last frame; never append source text to the spool.
class HeaderRecovery {
    using Unit=storage::Unit;
    using Files=storage::Files;
    using Spool=storage::Spool;
    std::map<std::string,File> pending;
    std::set<std::string> edited;
    size_t bytes=0;

    // The single-file scanner records quoted paths encountered before #error.
    // Unknown record kinds are not evidence and must not produce graph edges.
    static std::vector<Include> watches(Text records,std::set<std::string>* required=nullptr) {
        Reader r{records};
        std::vector<Include> found;
        while (!r.empty()) {
            auto kind=r.text(),name=r.text();
            auto line=r.number(),column=r.number();
            if (required && kind=="cpp-required-v1") required->emplace(name);
            if (kind=="cpp-watch-v1" && header_path(name) && !name.starts_with('/') &&
                name.find(':')==Text::npos && name.find("..")==Text::npos && name.find('\\')==Text::npos)
                found.push_back({std::string(name),line,column,false});
        }
        return found;
    }

    // A sparse index can supply just the summaries of referenced headers.
    static std::string modules(const Files::value_type& entry,Spool& spool) {
        const auto& [path,unit]=entry;
        if (unit.lazy) return storage::declarations_only(path,unit,*spool.graph).modules;
        return storage::unpack(path,spool.load(unit.slice)).modules;
    }

    // Use local and configured roots first. A conventional include/ directory
    // under an ancestor is usable only when the delivered match is unique.
    std::optional<Files::const_iterator> resolve(const Files& files,const std::string& source,
            const Project& project,const std::string& name,bool checking) const {
        auto lookup=[&](const fs::path& dir) {
            auto candidate=(dir/name).lexically_normal().generic_string();
            if (checking && edited.contains(candidate)) throw ReplayRequired{};
            return files.find(candidate);
        };
        auto dir=fs::path(source).parent_path();
        auto match=lookup(dir);
        if (match!=files.end()) return match;
        if (project.includes.size()>128) return std::nullopt;
        for (const auto& root:project.includes) {
            match=lookup(root);
            if (match!=files.end()) return match;
        }
        if (!project.includes.empty()) return files.end();
        for (unsigned depth=0;depth<32;++depth) {
            auto next=lookup(dir/"include");
            if (next!=files.end()) {
                if (match!=files.end()) return std::nullopt;
                match=next;
            }
            if (dir.empty()) return match;
            dir=dir.parent_path();
        }
        return std::nullopt;
    }

    // No definition is imported from a rejected header or an incomplete
    // record. No filesystem lookup is performed when the path is absent.
    static HeaderFlags flags(const Files::value_type& entry,Spool& spool) {
        HeaderFlags result;
        result.incomplete=true;
        if (entry.second.errors) return result;
        auto data=modules(entry,spool);
        Reader r{data};
        while (!r.empty()) {
            auto kind=r.text(),name=r.text();
            r.number();
            r.number();
            if (kind=="cpp-guard-v2") {
                result.guard=name;
                result.incomplete=false;
            }
            if (kind=="cpp-flag-v1") result.names.emplace_back(name);
            if (kind=="cpp-opaque-v1") result.opaque.emplace(name);
        }
        return result;
    }

    // The first failing guard selects candidates, never a subset of their
    // side effects. Include order and duplicate guards are replayed by the lexer.
    HeaderImports imports_for(const Files& files,Spool& spool,const std::string& path,
            const Project& project,const std::vector<Include>& probes,const std::set<std::string>& required) const {
        HeaderImports imports;
        bool relevant=false;
        size_t remaining=32*1024*1024;
        for (const auto& probe:probes) {
            if (imports.contains(probe.path)) continue;
            auto match=resolve(files,path,project,probe.path,false);
            if (!match) return {};
            auto& header=imports[probe.path];
            if (*match==files.end()) continue;
            header=flags(**match,spool);
            if (header.incomplete) return {};
            // Bound retained names across all includes before the separate
            // preprocessor work budget is applied during replay.
            size_t cost=header.guard.size()+64;
            for (const auto& name:header.opaque) cost+=name.size()+64;
            for (const auto& name:header.names) cost+=name.size()+64;
            if (cost>remaining) return {};
            remaining-=cost;
            if (required.contains(header.guard)) relevant=true;
            for (const auto& name:header.names)
                if (required.contains(name)) relevant=true;
        }
        if (!relevant) return {};
        return imports;
    }
public:
    // Normal settings fingerprints are odd. Reserve an even nonzero value
    // for units whose preprocessing must be reconsidered on a header delta.
    static bool watched(const Unit& unit) { return unit.config && !(unit.config&1); }

    void changed(const std::string& path) {
        if (header_path(path)) edited.insert(path);
    }

    // A successful first pass always wins. Exclude syntax and plugin paths
    // whose own callbacks or token cache must see each source exactly once.
    void collect(const Options& options,const File& file,const Facts& facts,Unit& unit) {
        if (!options.semantic || !facts.errors || options.syntax || options.tokenCache ||
            registered(options.languages,file.path) || facts.modules.empty()) return;
        auto language=provider(file.path);
        if ((language!="native-c" && language!="native-cpp") || watches(facts.modules).empty()) return;
        if (pending.size()>=256 || bytes+file.text.size()>16*1024*1024) return;
        unit.config&=~uint64_t(1);
        bytes+=file.text.size();
        pending.emplace(file.path,file);
    }

    bool needs_directory() const { return !pending.empty() || !edited.empty(); }

    // Rebind only after normal preprocessing succeeds. A header-only update
    // cannot safely reparse a prior consumer without its original source.
    template<class Publish>
    void finish(Files& files,Spool& spool,const Options& options,Publish publish) {
        if (!edited.empty()) {
            for (const auto& entry:files) {
                if (!watched(entry.second) || pending.contains(entry.first)) continue;
                auto project=spool.context.select(entry.first);
                for (const auto& probe:watches(modules(entry,spool)))
                    resolve(files,entry.first,project,probe.path,true);
            }
        }
        for (auto& [path,file]:pending) {
            auto entry=files.find(path);
            auto project=spool.context.select(path);
            std::set<std::string> required;
            auto probes=watches(modules(*entry,spool),&required);
            auto imports=imports_for(files,spool,path,project,probes,required);
            if (imports.empty()) continue;
            auto source=file;
            auto result=semantic_headers(source,project,options.defines,nullptr,0,options.structure,false,&imports);
            if (result.errors) continue;
            Writer watch;
            for (const auto& probe:probes)
                header_record(watch,"cpp-watch-v1",probe.path,probe.line,probe.column);
            result.modules+=watch.data;
            publish(file,entry->second,result);
        }
    }
};
}
