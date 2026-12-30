#pragma once
#include "resolution/consumer_index.hpp"
#include "storage/consumer_rows.hpp"
#include "objects_facts.hpp"
#include <bitset>
#include <cstdlib>
#include <unordered_set>

namespace ct::storage::consumers {
using Keys=std::unordered_set<std::string>;

// Existing snapshots store both T and global::T as base spellings. Keep
// the wire format untouched and reach either spelling at every frontier.
inline std::string hierarchy_alias(Text key) {
    if (!key.starts_with("cs:h:")) return {};
    key.remove_prefix(5);
    if (key.starts_with("global::")) return "cs:h:"+std::string(key.substr(8));
    return "cs:h:global::"+std::string(key);
}

inline void expand_hierarchy(Keys& frontier) {
    Keys extra;
    for (const auto& key:frontier) {
        auto alias=hierarchy_alias(key);
        if (!alias.empty()) extra.insert(std::move(alias));
    }
    frontier.merge(extra);
}

// Fold a dependency key to two bytes. A collision can only cause an
// additional decompression. The resolver always checks the complete key.
inline uint16_t tag(Text key) {
    auto h=hash(key);
    h^=h>>32;
    return uint16_t(h^(h>>16));
}

// Store fingerprints beside each file summary, independent of file order.
// A fresh row owns its bytes in the spool until the directory is published.
inline void capture(Unit& unit,Spool& spool) {
    if (unit.needs.size()>=unknown/2) throw std::length_error("too many dependency keys");
    std::string data;
    data.reserve(2*unit.needs.size());
    for (auto& key:unit.needs) {
        auto value=tag(key);
        data.append(reinterpret_cast<const char*>(&value),sizeof(value));
    }
    if (!data.empty()) unit.tags=spool.store(data);
}

// Scan mapped unaligned fingerprints without allocating per-file sets.
inline bool candidate(Text tags,const std::bitset<65536>& wanted) {
    while (!tags.empty()) {
        uint16_t value;
        std::memcpy(&value,tags.data(),sizeof(value));
        if (wanted[value]) return true;
        tags.remove_prefix(sizeof(value));
    }
    return false;
}

// Prove that none of the lexical, typed or module passes can emit a site.
// In particular an unresolved property access can be absent from the old
// graph. Check the whole access stream, including previously silent sites.
inline bool independent_functions(const Facts& facts,Keys& names) {
    if (facts.errors || !facts.references.empty() || !facts.modules.empty() ||
        !facts.hardware.empty() || facts.objects.empty()) return false;
    Reader typed{facts.objects};
    Reader declarations{typed.text()};
    if (!typed.empty()) return false;
    while (!declarations.empty()) {
        auto d=objects::Declaration::load(declarations);
        if (d.flags!=objects::method || !d.key.empty()) return false;
    }
    for (const auto& node:facts.nodes) {
        if (node.kind=="module") continue;
        if (node.kind!="function" || !names.insert(node.name).second) return false;
    }
    return true;
}

// Experimental zero-consumer case. Admit a single replacement in a closed
// set of native TS files. A failed proof leaves all dirty marks intact, and
// the normal family pass can reuse any records decoded for the proof.
inline bool independent_typescript(Files& files,Spool& spool,const Options& options,const Keys& touched) {
    const char* enabled=std::getenv("CT_EXPERIMENTAL_TS_REBIND");
    if (!enabled || Text(enabled)!="1" || touched.size()!=1 || options.languages ||
        options.syntax || options.structure || options.infer) return false;
    auto edit=files.find(*touched.begin());
    if (edit==files.end() || !edit->second.priorFacts.size) return false;
    for (const auto& [path,unit]:files) {
        if (provider(path)!="native-typescript" || unit.errors || unit.config || unit.tagBytes())
            return false;
    }
    // A repeated name across the two versions of the same unit is fine.
    // Check the union against each untouched unit, without copying the set.
    Keys names,prior;
    const auto& replacement=edit->second;
    if (!independent_functions(unpack(edit->first,spool.load(replacement.priorFacts)),prior) ||
        !independent_functions(unpack(edit->first,spool.load(replacement.slice)),names)) return false;
    names.merge(prior);
    for (auto& [path,unit]:files) {
        if (path==edit->first) continue;
        if (unit.dirty) return false;
        auto packed=unit.lazy ? hydrate(path,unit,spool,true) : spool.load(unit.slice);
        if (!independent_functions(unpack(path,packed),names)) return false;
    }
    return true;
}

// Intersect the exact input keys even after a posting hit. A hash collision
// may load an extra record but must never propagate to the next frontier.
inline void propagate(Unit& unit,const Keys& pending,Keys& seen,Keys& next) {
    for (const auto& need:unit.needs) {
        if (!pending.contains(need)) continue;
        unit.dirty=true;
        // Method calls are terminal. Check any type and field triggers too.
        if (need.starts_with("cs:m:")) continue;
        for (const auto& key:unit.provides)
            if (seen.insert(key).second) next.insert(key);
        break;
    }
}

// The index describes the last published revision. Its ordinals locate
// surviving files. Newly parsed rows must use the current dependency keys.
template<class Visitor>
void visit_frontier(Files& files,Spool& spool,const Keys& pending,const Keys& touched,Visitor visit) {
    std::set<Id> ids;
    bool indexed=true;
    for (const auto& key:pending) {
        if (!consumer_candidates(spool,key,ids)) {
            indexed=false;
            break;
        }
    }
    if (indexed) {
        visit_consumers(files,spool,ids,visit);
        for (const auto& path:touched) {
            auto it=files.find(path);
            if (it!=files.end() && it->second.priorFile==unknown) visit(it->first,it->second);
        }
        return;
    }
    // Older segmented snapshots contain only the per-file tag filter.
    std::bitset<65536> wanted;
    for (const auto& key:pending) wanted.set(tag(key));
    for (auto& [path,unit]:files)
        if (!unit.lazy || candidate(unit.priorTags,wanted)) visit(path,unit);
}

// Follow a small transitive frontier. Broad, deep or non-segmented updates return
// to full invalidation with the original seeds, including already decoded rows.
inline bool narrow(Files& files,Spool& spool,bool semantic,const Keys& seeds,const Keys& touched) {
    if (!spool.relative) return false;
    if (seeds.empty()) return true;
    if (seeds.size()>256) return false;
    Keys pending=seeds,seen=seeds;
    for (unsigned depth=0;depth<5 && pending.size()<=256;++depth) {
        expand_hierarchy(pending);
        // Expanded params X[] compares actual arguments against X. The
        // same dependency is needed when a project first declares X.
        Keys arrays;
        for (auto& key:pending)
            if (key.starts_with("cs:t:")) arrays.insert(key+"[]");
        pending.merge(arrays);
        Keys next;
        visit_frontier(files,spool,pending,touched,[&](const std::string& path,Unit& unit) {
            if (unit.lazy) hydrate(path,unit,spool,semantic);
            propagate(unit,pending,seen,next);
        });
        if (next.empty()) return true;
        pending.swap(next);
    }
    return false;
}
}
