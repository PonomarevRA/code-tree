#pragma once
#include "fact_store.hpp"
#include "objects_facts.hpp"
#include <bitset>
#include <cstdlib>
#include <unordered_set>

namespace ct::storage::consumers {
using Keys=std::unordered_set<std::string>;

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

// Follow a small transitive frontier. Broad, deep or non-segmented updates return
// to full invalidation with the original seeds, including already decoded rows.
inline bool narrow(Files& files,Spool& spool,bool semantic,const Keys& seeds) {
    if (!spool.relative) return false;
    if (seeds.empty()) return true;
    if (seeds.size()>256) return false;
    Keys pending=seeds,seen=seeds;
    for (unsigned depth=0;depth<5 && pending.size()<=256;++depth) {
        // Expanded params X[] compares actual arguments against X. The
        // same dependency is needed when a project first declares X.
        Keys arrays;
        for (auto& key:pending)
            if (key.starts_with("cs:t:")) arrays.insert(key+"[]");
        pending.merge(arrays);
        std::bitset<65536> wanted;
        for (auto& key:pending) wanted.set(tag(key));
        Keys next;
        for (auto& [path,unit]:files) {
            if (unit.lazy) {
                if (!candidate(unit.priorTags,wanted)) continue;
                hydrate(path,unit,spool,semantic);
            }
            for (auto& need:unit.needs) {
                if (!pending.contains(need)) continue;
                unit.dirty=true;
                // Binding a method call cannot change the caller's declared
                // signature. Still process type and field triggers in this row.
                if (need.starts_with("cs:m:")) continue;
                for (auto& key:unit.provides)
                    if (seen.insert(key).second) next.insert(key);
                break;
            }
        }
        if (next.empty()) return true;
        pending.swap(next);
    }
    return false;
}
}
