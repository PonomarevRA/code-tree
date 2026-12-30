#pragma once
#include "fact_store.hpp"

namespace ct::storage {
// Seek to the first surviving path in each requested directory page. File
// ordinals refer to the previous snapshot, so insertions and deletions do
// not shift the lookup. Replacements are processed from the input stream.
template<class Visitor>
void visit_consumers(Files& files,const Spool& spool,const std::set<Id>& ids,Visitor visit) {
    auto id=ids.begin();
    while (id!=ids.end()) {
        size_t page=*id/FilePage::rows;
        const auto last=spool.pages.at(page).last;
        auto it=page ? files.upper_bound(std::string(spool.pages[page-1].last)) : files.begin();
        while (id!=ids.end() && *id/FilePage::rows==page) {
            while (it!=files.end() && it->first<=last) {
                auto ordinal=it->second.priorFile;
                if (ordinal!=unknown && ordinal>*id) break;
                if (ordinal==*id) visit(it->first,it->second);
                ++it;
                if (ordinal==*id) break;
            }
            ++id;
        }
    }
}
}
