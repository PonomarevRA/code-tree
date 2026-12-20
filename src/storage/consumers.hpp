#pragma once
#include "fact_store.hpp"
#include <bitset>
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
