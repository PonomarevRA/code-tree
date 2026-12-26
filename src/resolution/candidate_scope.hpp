#pragma once
#include "../fact_store.hpp"

namespace ct::storage::resolution {
using Entries=std::vector<const Files::value_type*>;

// Old ordinals remain valid only while every exported key and file count
// matches. Empty files can share a start ordinal with their successor.
inline Id owner(const Entries& entries,Id target) {
    auto past=std::upper_bound(entries.begin(),entries.end(),target,
        [](Id id,auto entry){ return id<entry->second.old; });
    if (past==entries.begin()) throw std::runtime_error("missing binding owner");
    auto& unit=(*std::prev(past))->second;
    if (target-unit.old>=unit.count) throw std::runtime_error("bad binding target");
    return Id(past-entries.begin()-1);
}

// Typed Java keys are J: names. TS types and ES aliases use T: and E:.
// Fall back to the whole language family if the index cannot narrow the
// scope safely for descendants, duplicate claims or transitive imports.
class CandidateScope {
    bool java=false,web=false;

    // The module table exports include paths and coordinates. In a stable
    // revision no project, include root or file path has changed. The previous
    // 'includes' edges therefore name exactly the same direct header providers.
    // The normal module resolver rechecks paths and overloads on the new calls.
    static bool headers(const Unit& unit,const Snapshot& graph,const Entries& entries,
                        std::set<Id>& selected) {
        if (!unit.count) return false;
        auto source=graph.node(unit.old+unit.count-1);
        if (graph.text(source.kind)!="module") return false;
        for (Id i=0;i<source.count;++i) {
            auto site=graph.call(source.first+i);
            if (graph.text(site.reason)!="includes") continue;
            if (site.target==unknown) return false;
            auto file=owner(entries,site.target);
            const auto& target=entries[file]->second;
            if (site.target!=target.old+target.count-1) return false;
            selected.insert(file);
        }
        return true;
    }

public:
    // Carry unresolved and ambiguous names through the same full language
    // resolver as a cold build. Unknown dependency formats take the global path.
    bool collect(const Files::value_type& entry,const Facts& facts,const Snapshot& graph,
                 const Entries& entries,std::set<Id>& selected) {
        auto& [path,unit]=entry;
        bool imports=false;
        for (auto& key:unit.needs) {
            if (key.starts_with("shell:include:") || key.starts_with("science:scope:")) return false;
            if (key.starts_with("es:export:")) imports=true;
        }
        if (!imports && facts.modules.empty() && facts.objects.empty()) return true;
        auto lang=provider(path);
        if (lang=="native-java") java=true;
        else if (lang=="native-typescript" || lang=="native-javascript") web=true;
        else if ((lang=="native-c" || lang=="native-cpp") && !imports && facts.objects.empty())
            return headers(unit,graph,entries,selected);
        else return false;
        return true;
    }

    bool typed() const { return java || web; }

    // Sparse edits visit only the posting list. Family scans walk the file
    // ordinals once, merging direct cross-language hits without a set per file.
    template<class Emit>
    void visit(const Entries& entries,const std::set<Id>& selected,bool scoped,Emit emit) const {
        if (scoped || !typed()) {
            for (Id id:selected) emit(id);
            return;
        }
        auto direct=selected.begin();
        for (Id id=0;id<entries.size();++id) {
            if (direct!=selected.end() && *direct==id) {
                ++direct;
                emit(id);
                continue;
            }
            auto lang=provider(entries[id]->first);
            if ((java && lang=="native-java") ||
                (web && (lang=="native-typescript" || lang=="native-javascript"))) emit(id);
        }
    }
};
}
