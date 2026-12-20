#pragma once
#include "storage/catalog.hpp"
#include <charconv>

namespace ct::storage {
// Decode a prefix-coded directory row after the path. The directory supplies the
// node base. Absolute frames also carry a copy for cross-checking.
inline void read_summary(Unit& unit,Reader& directory,Reader& docs,size_t base,bool semantic,bool relative) {
    unit.fingerprint=catalog::wide(directory);
    unit.exports=catalog::wide(directory);
    auto flags=directory.count();
    if (flags>7 || (flags&5)==5 || (!semantic && (flags&2))) throw std::runtime_error("bad file flags");
    unit.objc=flags&1;
    unit.inferredV=flags&4;
    if (flags&2) unit.config=catalog::wide(directory);
    unit.old=unit.base=Id(base);
    unit.count=directory.count();
    unit.errors=directory.count();
    unit.dirty=false;
    unit.priorSummary=directory.take(directory.count());
    if (relative) {
        unit.priorTags=directory.take(directory.count());
        if (unit.priorTags.size()%2) throw std::runtime_error("bad consumer fingerprints");
    }
    unit.priorComments=docs.take(directory.count());
    unit.lazy=true;
}

// Walk one mapped group. Paths may share all but one byte with the previous
// group, so initialize prefix decoding from that group's verified last key.
template<class Visitor>
void visit_page(const Spool& spool,size_t index,bool semantic,Visitor visit) {
    auto prior=spool.preceding(index);
    const auto& page=spool.pages.at(index);
    Reader directory{spool.directory.substr(prior.directoryEnd,page.directoryEnd-prior.directoryEnd)};
    Reader docs{{}};
    Text previous=prior.last;
    std::string last;
    size_t base=prior.nodeEnd,ordinal=index*FilePage::rows;
    size_t count=std::min(spool.cached_files-ordinal,FilePage::rows);
    for (size_t n=0;n<count;++n) {
        auto path=SymbolIndex::path(directory,previous);
        if (path<=previous) throw std::runtime_error("unordered page entry");
        Unit unit;
        read_summary(unit,directory,docs,base,semantic,spool.relative);
        unit.directoryEnd=page.directoryEnd-directory.data.size();
        unit.priorFile=Id(ordinal+n);
        base+=unit.count;
        if (base>page.nodeEnd) throw std::runtime_error("bad page ordinal");
        visit(path,unit);
        last=std::move(path);
        previous=last;
    }
    directory.end();
    if (previous!=page.last || base!=page.nodeEnd) throw std::runtime_error("bad page boundary");
}

// Only existing paths can use the sparse transaction. A structural change,
// standalone index or documentation stream takes the ordinary directory route.
inline bool select_group(const Options& options,Files& files,Spool& spool,Text path) {
    auto it=std::lower_bound(spool.pages.begin(),spool.pages.end(),path,
        [](const FilePage& page,Text key){return page.last<key;});
    if (it==spool.pages.end()) return false;
    size_t index=it-spool.pages.begin();
    auto prior=spool.preceding(index);
    Reader records{spool.records.substr(prior.recordEnd,it->recordEnd-prior.recordEnd)};
    FactGroups groups;
    bool found=false;
    visit_page(spool,index,options.semantic,[&](const std::string& name,Unit& unit){
        auto record=records.text();
        records.take(groups.advance(record.size()));
        unit.stored_offset=size_t(record.data()-spool.cache->view().data());
        unit.stored_length=record.size();
        found|=name==path;
        files.emplace_hint(files.end(),name,std::move(unit));
    });
    records.end();
    if (!found) {
        files.clear();
        return false;
    }
    spool.selected=index;
    return true;
}

// Resume the exact order-dependent FNV stream at the last unchanged
// checkpoint. A changed prefix still requires refreshing every later state.
inline uint64_t manifest(const Files& files,Spool& spool,bool semantic) {
    size_t first=spool.relative ? spool.selected : 0;
    uint64_t digest=first ? spool.manifests.at(first-1) : catalog::seed;
    for (size_t index=first;index<spool.pages.size();++index) {
        if (index==spool.selected) {
            for (const auto& [path,unit]:files)
                digest=hash(path,digest)^unit.fingerprint;
        } else {
            visit_page(spool,index,semantic,[&](Text path,const Unit& unit) {
                digest=hash(path,digest)^unit.fingerprint;
            });
        }
        if (spool.relative) spool.manifests.at(index)=digest;
    }
    return digest;
}
}
