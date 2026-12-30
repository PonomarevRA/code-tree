#pragma once
#include "csharp_demand.hpp"
#include "fact_store.hpp"
#include <unordered_set>

namespace ct::storage::resolution {
// Postings in bindings.ctb address the old path order. Only existing paths
// in a complete, ordered directory may use those offsets. Fresh facts always
// take precedence, including types that are absent from the pinned index.
class CSharpCatalog {
    Spool& spool;
    const Snapshot& previous;
    Activity& stats;
    const std::vector<bool>& methods;
    std::vector<const Files::value_type*> directory;
    std::map<Id,Facts> loaded;
    std::unordered_set<std::string> requested;
    std::set<Id> pending;
    bool exceeded=false;
    size_t remaining=64u<<20;
    static constexpr size_t maxFiles=8192;

    // A stable edit can run before the publisher assigns final ordinals.
    Id base(const Unit& unit) const { return spool.stable ? unit.old : unit.base; }

    // Query each mapped bucket only once. Collisions add candidates, never
    // answers. Only the normal C# resolver may decide what a name means.
    void request(Text prefix,Text name) {
        if (exceeded || name.empty()) return;
        std::string key(prefix);
        key.append(name);
        if (!requested.insert(key).second) return;
        if (requested.size()>16384) {
            exceeded=true;
            return;
        }
        candidates(spool,key,pending,stats);
        if (pending.size()>maxFiles) exceeded=true;
    }

    // Load bodies only for dirty files. Keep a bounded cache across discovery
    // rounds, so a shared provider never requires two summary expansions.
    bool include(Id id) {
        auto& [path,unit]=*directory.at(id);
        if (!path.ends_with(".cs") || loaded.contains(id)) return true;
        if (loaded.size()>=maxFiles) return false;
        Facts facts;
        if (unit.lazy) {
            // The node block is streamed by publish_stream separately.
            ++stats.summaryFiles;
            auto raw=unpack_summary(unit.priorSummary,previous,unit.old,unit.count,methods);
            Reader input{raw};
            facts.declarations=input.text();
            // A clean provider only contributes C# declarations. Module,
            // hardware and object payloads affect its own binding, not ours.
        } else facts=unpack(path,spool.load(unit.slice));
        if (unit.dirty && (!facts.modules.empty() || !facts.objects.empty() ||
                            !facts.hardware.empty())) return false;
        size_t bytes=facts.nodes.size()*sizeof(Node)+facts.declarations.size()+facts.references.size();
        if (bytes>remaining) return false;
        remaining-=bytes;
        loaded.emplace(id,std::move(facts));
        return true;
    }

    // A structural change shifts global IDs but preserves file ordinals.
    // Seed by exact symbol hits, including every owner of an overload. A
    // verified single caller can request binding of only its changed sites.
    bool seed(const Files& files,const Facts* singleCaller) {
        if (!spool.bindings || methods.empty() || files.size()!=spool.cached_files) return false;
        directory.reserve(files.size());
        for (auto& entry:files) {
            const auto& unit=entry.second;
            if (!unit.directoryEnd || unit.old==unknown) return false;
            Id id=Id(directory.size());
            directory.push_back(&entry);
            if (unit.dirty) {
                if (!include(id)) return false;
                if (singleCaller) loaded.at(id).references=singleCaller->references;
            } else if (entry.first.ends_with(".cs")) {
                for (Id n=0;n<unit.count;++n) {
                    if (!methods.at(unit.old+n)) continue;
                    if (!include(id)) return false;
                    break;
                }
            }
        }
        return true;
    }

public:
    CSharpCatalog(Spool& spool,const Snapshot& previous,Activity& stats,const std::vector<bool>& methods)
        :spool(spool),previous(previous),stats(stats),methods(methods) {}

    // Provider discovery is monotone. Recreate the resolver in file order so
    // ambiguity, reference assemblies and dispatch order match a cold build.
    // No provisional edge escapes a growing or incomplete closure. A filtered
    // caller must be the sole dirty file used to compute the method mask.
    Bound bind(const Files& files,const Facts* singleCaller=nullptr) {
        if (!seed(files,singleCaller)) return {};
        for (int round=0;round<12;++round) {
            auto resolver=cs_demand_resolver(
                [&](Text path){ return spool.context.assembly_scope(path); },
                [&](Text prefix,Text name){ request(prefix,name); });
            for (auto& [id,facts]:loaded) {
                auto& [path,unit]=*directory[id];
                resolver->add_summary(path,base(unit),unit.count,facts.declarations);
            }
            Bound groups;
            for (auto& [id,facts]:loaded) {
                auto& [path,unit]=*directory[id];
                if (!unit.dirty) continue;
                auto& graph=groups[path];
                graph.nodes=facts.nodes;
                resolver->bind(path,base(unit),facts,graph);
            }
            if (exceeded) return {};
            auto prior=loaded.size();
            for (Id id:pending)
                if (!include(id)) return {};
            pending.clear();
            if (prior==loaded.size()) return groups;
        }
        return {};
    }
};
}
