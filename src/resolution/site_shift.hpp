#pragma once
#include "objects_facts.hpp"

namespace ct::storage::resolution {
// A token inserted before an existing call can move the site without changing
// any name or receiver. Preserve the lexical/object coordinate join exactly.
class SiteShift {
    std::unordered_map<uint64_t,Id> columns;
    std::unordered_map<uint64_t,Id> origins;
    bool shifted=false;

    // Rows begin with caller (and owner for typed accesses), line, column.
    // Require a bijection even where both passes describe the same site.
    bool match(Text before,Text after,bool typed) {
        Reader a{before},b{after};
        if (a.number()!=b.number()) return false;
        if (typed && a.number()!=b.number()) return false;
        Id line=a.number();
        if (line!=b.number()) return false;
        Id old=a.number(),now=b.number();
        if (!line || !old || !now || a.data!=b.data) return false;
        shifted|=old!=now;
        auto first=columns.emplace(objects::location(line,old),now).first;
        auto second=origins.emplace(objects::location(line,now),old).first;
        return first->second==now && second->second==old;
    }

public:
    // Require the same ordered facts. Never infer correspondence from names alone.
    bool match(const std::vector<Text>& before,const std::vector<Text>& after,bool typed) {
        if (before.size()!=after.size()) return false;
        for (size_t i=0;i<before.size();++i)
            if (!match(before[i],after[i],typed)) return false;
        return true;
    }
    bool changed() const { return shifted; }

    // Module and base-class edges take their coordinates from separate,
    // unchanged declaration records, even if they coincide with a call.
    void apply(Site& site) const {
        if (site.reason=="imports" || site.reason=="inherits" || site.reason=="implements") return;
        auto it=columns.find(objects::location(site.line,site.column));
        if (it!=columns.end()) site.column=it->second;
    }
};
}
