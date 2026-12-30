#pragma once
#include "candidate_scope.hpp"
#include "dependencies.hpp"

namespace ct::storage::resolution {
// Build the transitive candidate set before registering any declarations.
// Resolver registration must retain file order for aliases and overloads.
class DependencyScope {
    Spool& spool;
    Activity& stats;
    std::set<Id>& selected;
    std::vector<Id> pending;
    std::unordered_set<std::string> looked;
    bool chained=false;

    // A bucket collision adds more declarations. Exact comparison remains
    // in the resolver. A file already scheduled cannot re-enter the queue.
    void follow(std::string key) {
        if (!looked.insert(key).second) return;
        std::set<Id> hits;
        candidates(spool,key,hits,stats);
        for (Id id:hits)
            if (selected.insert(id).second) pending.push_back(id);
    }

    // Leading receiver keys seed the lookup. Later access steps consume
    // return types, including those of lexical methods in another file.
    void accesses(const Facts& facts) {
        if (facts.objects.empty()) return;
        Reader in{facts.objects};
        in.text();
        while (!in.empty()) {
            auto access=objects::Access::load(in);
            if (access.receiver.previous!=unknown) chained=true;
            if (!access.receiver.key.empty()) follow("obj:"+access.receiver.key);
        }
    }

    // A TypeScript T: key is local to a single source file. A static receiver
    // never dispatches into descendants. If every ancestor is local too, no
    // external alias can change nominal lookup. A foreign posting, even a
    // bucket collision, conservatively requests the full typed closure.
    bool local_static(Id id,const Facts& facts) {
        if (facts.objects.empty()) return false;
        std::unordered_set<std::string> keys;
        Reader body{facts.objects};
        Reader declarations{body.text()};
        while (!declarations.empty()) {
            auto row=objects::Declaration::load(declarations);
            if (row.flags&(objects::type|objects::parent|objects::implements))
                keys.insert(row.key);
        }
        while (!body.empty()) {
            auto access=objects::Access::load(body);
            if (access.receiver.previous!=unknown || !(access.receiver.mode&objects::shared))
                return false;
            keys.insert(access.receiver.key);
        }
        for (const auto& key:keys) {
            if (!key.starts_with("T:")) return false;
            std::set<Id> providers;
            candidates(spool,"obj:"+key,providers,stats);
            if (!providers.empty() && (providers.size()!=1 || *providers.begin()!=id)) return false;
        }
        return true;
    }

    // Both stem and index providers must be present for directory fallback.
    void imports(const Facts& facts) {
        Reader in{facts.modules};
        while (!in.empty()) {
            auto kind=in.text(),name=in.text();
            in.number();
            in.number();
            if (kind=="java") follow("module:J:"+std::string(name));
            if (kind=="imports") {
                auto key="module:T:"+std::string(name);
                follow(key);
                follow(key+"/index");
            }
        }
    }

    // Lexical re-exports can have no nominal type facts at all.
    void forwarders(const Facts& facts) {
        Reader in{facts.declarations};
        while (!in.empty()) {
            auto local=in.number();
            in.text();
            if (local==unknown) {
                auto remote=in.text();
                if (remote.starts_with("es:export:") || remote.starts_with("rattle:route:"))
                    follow(std::string(remote));
            } else {
                in.number();
                in.number();
            }
        }
    }

    // Each candidate enters pending once, even for overlapping postings.
    // A lazy summary reconstructs exactly unit.count nodes. Reserve that
    // known cost for the entire new frontier before decoding its first file.
    // Keep direct providers in selected, but drop them from the queue if
    // their language has no transitive discovery pass.
    bool admit(const Entries& entries,size_t& checked,size_t& budget) {
        for (size_t i=checked;i<pending.size();++i) {
            auto& [path,unit]=*entries.at(pending[i]);
            if (!typed_provider(path) && !path.ends_with(".rt") && !path.ends_with(".lean")) continue;
            pending[checked++]=pending[i];
            if (unit.dirty || !unit.lazy) continue;
            size_t bytes=sizeof(Node)+path.size();
            if (unit.count>budget/bytes) return false;
            budget-=unit.count*bytes;
        }
        pending.resize(checked);
        return true;
    }

public:
    DependencyScope(Spool& spool,Activity& stats,std::set<Id>& selected):
        spool(spool),stats(stats),selected(selected),pending(selected.begin(),selected.end()) {}

    // Reuse expanded summaries in the declaration pass. A very wide family
    // returns to the bounded streaming scan before retaining too many nodes.
    // Only the proven single-member edit can skip unrelated TS exports.
    template<class Read>
    bool expand(const Entries& entries,const std::map<Id,Facts>& dirty,
                std::map<Id,Facts>& loaded,Read read,bool singleMember=false) {
        bool local=singleMember && dirty.size()==1 &&
                   local_static(dirty.begin()->first,dirty.begin()->second);
        if (!local) {
            for (auto& [id,facts]:dirty)
                if (typed_provider(entries.at(id)->first)) accesses(facts);
        }
        size_t budget=16u<<20,checked=0;
        for (size_t i=0;i<pending.size();++i) {
            // No posting can add another file. Stream the remaining summaries
            // in ordinal order during registration instead of retaining them.
            if (selected.size()==entries.size()) return true;
            if (checked<pending.size() && !admit(entries,checked,budget)) return false;
            if (i==pending.size()) break;
            Id id=pending[i];
            auto& entry=*entries.at(id);
            const Facts* facts;
            if (entry.second.dirty) facts=&dirty.at(id);
            else {
                facts=&loaded.emplace(id,read(entry)).first->second;
                size_t cost=facts->objects.size()+facts->declarations.size()+facts->modules.size();
                if (!entry.second.lazy) cost+=facts->nodes.size()*(sizeof(Node)+entry.first.size());
                if (cost>budget) return false;
                budget-=cost;
            }
            // A Lean name can be exported by an indirect import. Collect
            // every possible provider before the binder checks visibility.
            if (entry.first.ends_with(".lean")) {
                for (const auto& node:facts->nodes)
                    if (node.kind=="lean-import") follow("includes:lean:"+node.name);
                continue;
            }
            forwarders(*facts);
            if (!local) object_keys(*facts,chained,[&](Text key){ follow("obj:"+std::string(key)); });
        }
        // Import edges need the module anchor only. A class in an imported
        // file participates in dispatch only when its name was also reached
        // from the typed or lexical keys above. Do not expand its unrelated
        // siblings just because the same file provides a module.
        for (const auto& [id,facts]:dirty)
            if (typed_provider(entries.at(id)->first)) imports(facts);
        return true;
    }
};
}
