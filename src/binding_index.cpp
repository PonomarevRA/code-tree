#include "resolution/postings.hpp"
#include "resolution/dependencies.hpp"
#include <optional>

namespace ct::storage {
namespace {
using postings::Directory;
using postings::Posting;
constexpr Text magic="CTBIND02";
constexpr size_t footer=16;

// Bind the typed-index marker to its checksum. A flipped version byte
// must never silently enable typed lookup in a plain directory.
uint64_t row_check(Text records,uint64_t facts,Text format) {
    if (format==resolution::typed_magic) facts=hash(format,facts);
    return hash(records,facts);
}

// Stable edits preserve providers. Structural edits can add or remove the
// last typed file, so choose the same lookup mode as a fresh build.
Text format(const Files& files,const Spool& spool,const Options& options) {
    if (spool.stable) return spool.bindings->view().substr(0,magic.size());
    if (!options.semantic) return magic;
    for (const auto& entry:files)
        if (resolution::typed_provider(entry.first)) return resolution::typed_magic;
    return magic;
}

// The high bits of short FNV keys are correlated. Fold before truncation.
// Collisions only add files for the normal resolver to check by exact name.
Id bucket(Text key) {
    auto value=hash(key);
    return Id(value^(value>>32));
}

uint64_t checksum(Reader& reader) {
    uint64_t low=reader.number();
    return low | uint64_t(reader.number())<<32;
}

// Only the sorted posting bytes are reused. The footer pins this revision
// even if another transaction replaces the source directory during a PUT.
Text rows(const Spool& spool) {
    auto bytes=spool.bindings->view();
    return bytes.substr(magic.size(),bytes.size()-magic.size()-footer);
}

// C# methods already have exact name pages in symbols.cts. Keep hidden
// fields and type membership here. Keys borrow a single reusable row buffer.
void collect(Text path,Id file,Text keys,std::vector<Posting>& fresh) {
    Reader input{keys};
    for (Id n=input.number();n;--n) {
        auto key=input.text();
        if (path.ends_with(".cs") && key.starts_with("cs:m:")) continue;
        fresh.emplace_back(bucket(key),file);
    }
}

// Replacements behave like removal plus insertion, even when their ordinal
// stays fixed. Unchanged paths keep their relative order across structural edits.
std::string build_postings(const Files& files,Spool& spool) {
    std::vector<Id> remap(spool.bindings ? spool.cached_files : 0,unknown);
    std::vector<Posting> fresh;
    std::string keys;
    Id ordinal=0;
    size_t kept=0;
    for (auto& [path,unit]:files) {
        if (spool.bindings && unit.priorFile!=unknown) {
            remap.at(unit.priorFile)=ordinal;
            ++kept;
        } else {
            keys.clear();
            spool.append(unit.keys,keys);
            collect(path,ordinal,keys,fresh);
        }
        ++ordinal;
    }
    std::sort(fresh.begin(),fresh.end());
    auto end=std::unique(fresh.begin(),fresh.end());
    size_t count=end-fresh.begin();
    std::optional<Directory> prior;
    if (kept) {
        prior.emplace(rows(spool),remap.size());
        count+=prior->survivors(remap,kept);
    }
    // Fresh and retained ordinals are disjoint, even for colliding keys.
    postings::Encoder output(count,files.size());
    auto next=fresh.begin();
    if (prior) {
        prior->visit(remap,[&](Posting retained) {
            while (next!=end && *next<retained) output.append(*next++);
            output.append(retained);
        });
    }
    while (next!=end) output.append(*next++);
    return output.finish();
}
}

// Validate the entire companion before accepting any input callbacks. Hash
// raw mapped bytes, without allocating a second copy or parsing each key.
void validate_bindings(Spool& spool,uint64_t check) {
    Text bytes=spool.bindings->view();
    if (bytes.size()<magic.size()+footer || (!bytes.starts_with(magic) && !bytes.starts_with(resolution::typed_magic)))
        throw std::runtime_error("invalid binding directory, rebuild with --incremental");
    Directory directory(rows(spool),spool.cached_files);
    Reader tail{bytes.substr(bytes.size()-footer)};
    if (checksum(tail)!=check || checksum(tail)!=row_check(rows(spool),check,bytes.substr(0,magic.size())))
        throw std::runtime_error("damaged or mismatched binding directory");
}

// A stable revision preserves file order and every exported key. Only its
// checksum footer needs replacement when the underlying fact bytes change.
WriteStats save_bindings(const fs::path& folder,const Options& options,const Files& files,Spool& spool) {
    auto& base=options.previous;
    BlockWriter output(folder/"bindings.ctb",base.empty()?base:base/"bindings.ctb");
    std::string fresh;
    if (!spool.stable) fresh=build_postings(files,spool);
    Text records=spool.stable?rows(spool):Text(fresh);
    auto version=format(files,spool,options);
    output.write(version.data(),version.size());
    output.write(records.data(),records.size());
    uint64_t tail[]{spool.factCheck,row_check(records,spool.factCheck,version)};
    output.write(reinterpret_cast<const char*>(tail),sizeof(tail));
    return output.finish();
}

// Binary search directly in the mmap. The exact resolver sees all overloads,
// including ambiguous claims and files that export no graph vertex.
void candidates(const Spool& spool,Text key,std::set<Id>& result,Activity& stats) {
    ++stats.bindingLookups;
    Directory directory(rows(spool),spool.cached_files);
    directory.lookup(bucket(key),spool.cached_files,result);
}
}
