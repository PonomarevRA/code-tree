#pragma once
#include "dependency_scope.hpp"
#include "method_slice.hpp"

namespace ct::storage::resolution {
// A lone inserted or removed method can shift all following node IDs. Only
// file ordinals still point into the old postings. The pipeline has checked
// the directory size and single dirty member. Register providers at new bases
// only after proving the full typed closure fits the discovery budget.
template<class Translate>
Bound bind_member(const Files& files,Spool& spool,const Snapshot& previous,
                         Activity& stats,
                         Resolver& lexical,Resolver& objects,Resolver& modules,Translate translate) {
    if (!spool.bindings->view().starts_with(typed_magic)) return {};
    Entries entries;
    entries.reserve(files.size());
    Id edit=unknown;
    for (const auto& entry:files) {
        const auto& unit=entry.second;
        if (!unit.directoryEnd || unit.old==unknown) return {};
        if (unit.dirty) edit=Id(entries.size());
        entries.push_back(&entry);
    }
    if (edit==unknown) return {};
    const auto& [path,unit]=*entries[edit];
    for (const auto& key:unit.needs)
        if (key.starts_with("grammar-origin:")) return {};
    auto lang=provider(path);
    if (lang!="native-java" && lang!="native-typescript") return {};
    std::map<Id,Facts> dirty,loaded;
    auto& facts=dirty[edit];
    facts=unpack(path,spool.load(unit.slice));
    auto before=unpack(path,spool.load(unit.priorFacts));
    typed_delta::Edit change;
    if (!typed_delta::same_context(before,facts,change)) return {};

    // Complete discovery before touching any shared resolver. A budget
    // failure must leave the streaming declaration pass free of duplicates.
    std::set<Id> selected{edit};
    MethodSlice slice;
    slice.select_moved(before,facts,change);
    slice.candidates_for_slice(facts,unit,spool,selected,stats);
    auto read=[&](const Files::value_type& entry) {
        auto& [name,source]=entry;
        if (!source.lazy) return unpack(name,spool.load(source.slice));
        ++stats.summaryFiles;
        return declarations_only(name,source,previous);
    };
    DependencyScope closure(spool,stats,selected);
    if (!closure.expand(entries,dirty,loaded,read,lang=="native-typescript")) return {};
    for (Id id:selected) {
        const auto& entry=*entries.at(id);
        if (!typed_provider(entry.first)) continue;
        auto& [name,source]=entry;
        auto add=[&](const Facts& declarations) {
            lexical.add(name,source.base,declarations);
            if (!declarations.objects.empty()) objects.add(name,source.base,declarations);
            modules.add(name,source.base,declarations);
        };
        if (id==edit) add(facts);
        else if (auto found=loaded.find(id);found!=loaded.end()) add(found->second);
        else add(read(entry));
    }
    Bound result;
    auto& group=result[path];
    group.nodes.resize(facts.nodes.size());
    lexical.bind(path,unit.base,facts,group);
    objects.bind(path,unit.base,facts,group);
    auto retained=[&](Id id,const Node&) { return slice.retained(id); };
    stats.reusedMethods+=typed_delta::restore(previous,unit.old,change,facts.nodes,group,translate,retained);
    modules.bind(path,unit.base,facts,group);
    for (size_t i=0;i<group.nodes.size();++i)
        facts.nodes[i].unresolved=std::move(group.nodes[i].unresolved);
    group.nodes=std::move(facts.nodes);
    return result;
}
}
