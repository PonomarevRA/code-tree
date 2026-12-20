#include "symbol_index.hpp"
#include "fact_store.hpp"
#include <numeric>

namespace ct {
namespace {
constexpr Text dense="CTSYMB04",translated="CTSYMB05";
constexpr size_t pageRows=codec::rows;
constexpr uint64_t basis=14695981039346656037ULL;

// Check accidental damage and mixed revisions. The snapshot is not signed.
uint64_t update(uint64_t state,Text bytes) {
    for (unsigned char c:bytes) state=(state^c)*1099511628211ULL;
    return state;
}

// Read unaligned little-endian 64-bit checksums without type punning.
uint64_t wide(Reader& in) {
    uint64_t value;
    std::memcpy(&value,in.take(8).data(),8);
    return value;
}
}

// Pin the graph identity and validate bounds before accepting any index rows.
SymbolIndex::SymbolIndex(const fs::path& root,const Snapshot& graph):mapped(root/"symbols.cts") {
    Text raw=mapped.view();
    if (raw.size()<8) throw std::runtime_error("short symbol index");
    Reader data{raw.substr(0,raw.size()-8)};
    auto magic=data.take(8);
    if (magic!=dense && magic!=translated)
        throw std::runtime_error("symbol index version changed, rebuild with --incremental");
    if ((magic==translated && !graph.segmented()) || data.take(sizeof(Header))!=graph.encoded_header())
        throw std::runtime_error("damaged or mismatched symbol index");
    facts=wide(data);
    docs=wide(data);
    if (magic==translated) {
        // Tail length follows the translation so paged base offsets never shift.
        Text section=data.data;
        if (section.size()<12) throw std::runtime_error("short symbol table");
        Reader tail{section.substr(section.size()-12)};
        Id length=tail.number();
        if (length>section.size()-12 || length>symbols::Translation::maxBytes)
            throw std::runtime_error("oversized symbol table");
        footer=section.substr(section.size()-12-length);
        Text payload=footer.substr(0,length);
        if (update(basis,payload)!=wide(tail)) throw std::runtime_error("damaged symbol table");
        translation.decode(payload,graph.size());
        data.data.remove_suffix(footer.size());
    } else {
        translation.base=graph.size();
        if (graph.size()) translation.keep(0,graph.size(),0);
    }
    size_t count=translation.base;
    Text section=data.data;
    pages.take(data.data,(count+pageRows-1)/pageRows);
    order=section.substr(0,section.size()-data.data.size());
    entries=data.data;
}

// Check both companions even for a transaction containing no changes.
Text SymbolIndex::directory(uint64_t factCheck,uint64_t docCheck) const {
    Text raw=mapped.view();
    Reader tail{raw.substr(raw.size()-8)};
    if (update(basis,raw.substr(0,raw.size()-8))!=wide(tail))
        throw std::runtime_error("damaged symbol index");
    if (facts!=factCheck || docs!=docCheck) throw std::runtime_error("symbol companion mismatch");
    return entries;
}

// Queries verify the pages they touch. Updates verify the complete mapping
// before accepting the directory, including pages unrelated to the changes.
void SymbolIndex::page(size_t number,size_t count,std::span<Id> ids) const {
    Reader in{pages.block(number)};
    auto check=wide(in);
    if (update(basis^number,in.data)!=check) throw std::runtime_error("damaged symbol page");
    codec::decode(in.data,std::min(pageRows,count-number*pageRows),sizeof(Id),ids);
}

// An overloaded name yields all candidates in stable graph order up to limit.
std::vector<Id> SymbolIndex::exact(const Snapshot& graph,Text name,size_t limit) const {
    if (encoded().substr(8,sizeof(Header))!=graph.encoded_header())
        throw std::invalid_argument("index belongs to another graph");
    size_t lo=0,hi=translation.base,cached=SIZE_MAX;
    std::array<Id,pageRows> ids;
    auto at=[&](size_t row) {
        size_t part=row/pageRows;
        if (cached!=part) {
            page(part,translation.base,ids);
            cached=part;
        }
        Id id=ids[row%pageRows];
        return footer.empty()?id:translation.translate(id);
    };
    auto label=[&](Id id){return graph.text(graph.node(id).name);};
    auto live=[&](size_t& row,size_t end){
        while (row<end) {
            Id id=at(row);
            if (id!=unknown) return id;
            ++row;
        }
        return unknown;
    };
    // Probe the first live row at or after mid. When the remaining half is
    // entirely deleted, shrink to mid without throwing away a possible hit.
    while (lo<hi) {
        size_t mid=lo+(hi-lo)/2,probe=mid;
        Id id=live(probe,hi);
        if (id!=unknown && label(id)<name) lo=probe+1;
        else hi=mid;
    }
    const auto& added=translation.additions;
    auto next=std::lower_bound(added.begin(),added.end(),name,
        [&](Id id,Text key){return label(id)<key;});
    std::vector<Id> result;
    while (result.size()<limit) {
        Id base=live(lo,translation.base);
        Id extra=next!=added.end() ? *next : unknown;
        if (base!=unknown && label(base)!=name) base=unknown;
        if (extra!=unknown && label(extra)!=name) extra=unknown;
        if (base==unknown && extra==unknown) break;
        result.push_back(std::min(base,extra));
        if (base<extra) ++lo;
        else ++next;
    }
    return result;
}

// A stable edit reuses the current translation as-is. Structural changes
// compose retained runs or compact into a new dense permutation.
SymbolWriter::SymbolWriter(const fs::path& root,const fs::path& previous,const Snapshot& graph,
                           uint64_t factCheck,uint64_t docCheck,const SymbolIndex* stable,
                           const SymbolIndex* prior,const std::map<std::string,storage::Unit>* files)
    :file(root/"symbols.cts",previous.empty()?previous:previous/"symbols.cts"),checksum(basis) {
    if (stable) footer=stable->footer;
    else if (prior && files && graph.segmented() && prior->translation.base>pageRows) {
        symbols::Translation table;
        table.base=prior->translation.base;
        size_t cursor=0;
        for (const auto& [path,unit]:*files) {
            if (!unit.stored_length || !unit.count || unit.old==unknown) continue;
            table.retain(prior->translation,cursor,unit.old,unit.count,unit.base);
            if (table.runs.size()>table.budget()+1) break;
        }
        if (table.runs.size()<=table.budget()+1 && table.complete(graph)) {
            stable=prior;
            if (!table.additions.empty() || table.base!=graph.size()) {
                footer=table.encode();
                uint64_t check=update(basis,footer);
                Id length=Id(footer.size());
                footer.append(reinterpret_cast<const char*>(&length),sizeof(length));
                footer.append(reinterpret_cast<const char*>(&check),sizeof(check));
            }
        }
    }
    append(footer.empty()?dense:translated);
    append(graph.encoded_header());
    append({reinterpret_cast<const char*>(&factCheck),8});
    append({reinterpret_cast<const char*>(&docCheck),8});
    if (stable) { append(stable->ids()); return; }
    std::vector<Text> names;
    names.reserve(graph.size());
    for (Id i=0;i<graph.size();++i) names.push_back(graph.text(graph.node(i).name));
    std::vector<Id> ids(graph.size());
    std::iota(ids.begin(),ids.end(),0u);
    std::sort(ids.begin(),ids.end(),[&](Id a,Id b){
        if (names[a]==names[b]) return a<b;
        return names[a]<names[b];
    });
    // The trailing offset lets a reader validate the last page independently.
    // Each page starts a fresh delta stream, even across a run of equal names.
    const size_t parts=(ids.size()+pageRows-1)/pageRows;
    std::string payload((parts+1)*sizeof(uint64_t),'\0');
    for (size_t i=0;i<=parts;++i) {
        uint64_t at=payload.size();
        std::memcpy(payload.data()+i*sizeof(at),&at,sizeof(at));
        if (i==parts) break;
        size_t offset=i*pageRows;
        size_t bytes=std::min(pageRows,ids.size()-offset)*sizeof(Id);
        payload.resize(at+sizeof(uint64_t));
        codec::block(payload,{reinterpret_cast<const char*>(ids.data()+offset),bytes},sizeof(Id));
        uint64_t check=update(basis^i,Text(payload).substr(at+sizeof(uint64_t)));
        std::memcpy(payload.data()+at,&check,sizeof(check));
    }
    append(payload);
}

// Paths arrive in lexical order. Retain the common byte prefix implicitly.
// This changes only the name field, leaving summary slices directly mappable.
void SymbolWriter::entry(Text row) {
    Reader in{row};
    auto path=in.text();
    if (path.size()>4096) throw std::length_error("long symbol path");
    size_t prefix=0;
    while (prefix<std::min(lastPath.size(),path.size()) && path[prefix]==lastPath[prefix]) ++prefix;
    Id lengths=Id(prefix | ((path.size()-prefix)<<16));
    append({reinterpret_cast<const char*>(&lengths),sizeof(lengths)});
    append(path.substr(prefix));
    append(in.data);
    lastPath=path;
}

// Copy a contiguous run whose paths and preceding path have not changed.
// The next newly encoded row still needs the last path as its prefix base.
void SymbolWriter::reuse(Text encodedRows,Text last) {
    append(encodedRows);
    lastPath=last;
}

// Reconstruct a path in the same bounded space accepted by stream ingestion.
std::string SymbolIndex::path(Reader& row,Text previous) {
    Id lengths=row.number();
    Id prefix=lengths&65535,suffix=lengths>>16;
    if (!suffix || prefix>previous.size() || prefix+suffix>4096)
        throw std::runtime_error("bad symbol path");
    std::string result;
    result.reserve(prefix+suffix);
    result.append(previous.substr(0,prefix));
    result.append(row.take(suffix));
    return result;
}

void SymbolWriter::append(Text bytes) {
    checksum=update(checksum,bytes);
    file.write(bytes.data(),bytes.size());
}

WriteStats SymbolWriter::finish() {
    if (!footer.empty()) append(footer);
    file.write(reinterpret_cast<const char*>(&checksum),8);
    return file.finish();
}
}
