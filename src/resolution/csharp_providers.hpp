#pragma once
#include "fact_store.hpp"

namespace ct::storage::resolution {
// A clean file can supply a method to this C# pass only if a dirty site
// invokes that spelling. Keep every overload and every owner, including
// extensions and explicit implementations. Type and field rows are never
// filtered. A verified single caller may supply only its changed references
// when its surviving calls will be restored from the preceding snapshot.
inline std::vector<bool> requested_methods(const Files& files,Spool& spool,
                                           const Snapshot& previous,Activity& stats,
                                           const Facts* singleCaller=nullptr) {
    if (!spool.symbols || (!spool.relative && !spool.stable)) return {};
    std::set<std::string> names;
    size_t bytes=16u<<20;
    for (const auto& [path,unit]:files) {
        if (!unit.dirty) continue;
        if (unit.slice.size>bytes) return {};
        bytes-=unit.slice.size;
        Facts full;
        if (!singleCaller) full=unpack(path,spool.load(unit.slice));
        const auto& facts=singleCaller?*singleCaller:full;
        cs_queries(facts,[&](Text name,Text) {
            if (names.size()<=256) names.emplace(name);
        });
        if (names.size()>256) return {};
    }
    // Index by the *old* ordinal. All projected summaries refer to this same
    // snapshot, even after an insertion shifts the new declaration table.
    std::vector<bool> keep(previous.size());
    for (auto& name:names) {
        ++stats.bindingLookups;
        for (auto id:spool.symbols->exact(previous,name,previous.size()))
            keep.at(id)=true;
    }
    return keep;
}
}
