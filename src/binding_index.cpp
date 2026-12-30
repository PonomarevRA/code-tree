#include "resolution/consumer_index.hpp"
#include "resolution/posting_ranges.hpp"
#include "resolution/dependencies.hpp"
#include <optional>

namespace ct::storage {
namespace {
using postings::Directory;
using postings::Posting;
constexpr Text magic="CTBIND02";
constexpr size_t footer=16;

// A zero posting count followed by more bytes cannot be a legacy table.
// Older readers reject the extra payload instead of treating consumers as
// providers. The outer version still controls nominal type resolution.
constexpr Text extension{"\0\0\0\0USE2",8};
struct Tables {
    Text providers,consumers;

    // Bind both sections, their lengths and lookup mode to this fact revision.
    // The checksum for a provider-only table remains exactly the legacy one.
    uint64_t check(uint64_t facts,Text version) const {
        if (version==resolution::typed_magic) facts=hash(version,facts);
        if (consumers.empty()) return hash(providers,facts);
        return hash(consumers,hash(providers,hash(extension,facts)));
    }

    // Keep mapped provider bytes borrowed across body-only edits.
    void write(BlockWriter& output) const {
        if (!consumers.empty()) {
            output.write(extension.data(),extension.size());
            uint64_t bytes=providers.size();
            output.write(reinterpret_cast<const char*>(&bytes),sizeof(bytes));
        }
        output.write(providers.data(),providers.size());
        if (!consumers.empty()) output.write(consumers.data(),consumers.size());
    }
};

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

// Both views borrow the same pinned mapping, never a reopened base path.
Tables mapped(const Spool& spool) {
    if (!spool.bindings) return {};
    auto bytes=spool.bindings->view();
    auto body=bytes.substr(magic.size(),bytes.size()-magic.size()-footer);
    if (!body.starts_with(extension)) return {body,{}};
    Reader input{body.substr(extension.size())};
    auto length=checksum(input);
    if (!spool.relative || length>=input.data.size())
        throw std::runtime_error("invalid consumer directory size");
    auto providers=input.take(length);
    return {providers,input.data};
}

// C# method providers live only in the exact symbol directory.
bool indexed_provider(Text path,Text key) {
    return !path.ends_with(".cs") || !key.starts_with("cs:m:");
}

// Both directions use the same file order. A replacement may change its
// consumers independently of its exported names.
struct Changes {
    std::vector<Id> remap;
    std::vector<Posting> providers,consumers;
    size_t kept=0;
    bool sameFiles;

    // C# methods already have exact provider pages in symbols.cts. Retain
    // all consumer keys, including method, type, field and hierarchy needs.
    void collect(Text path,Id file,Text keys,bool stable,bool reverse) {
        Reader input{keys};
        for (Id n=input.number();n;--n) {
            auto key=input.text();
            if (stable || !indexed_provider(path,key)) continue;
            providers.emplace_back(bucket(key),file);
        }
        if (reverse) {
            for (Id n=input.number();n;--n)
                consumers.emplace_back(bucket(input.text()),file);
            input.end();
        }
    }

    // The full directory is available whenever facts or file order change.
    Changes(const Files& files,Spool& spool,bool reuseProviders,bool reverse):
            remap(spool.bindings ? spool.cached_files : 0,unknown),
            sameFiles(spool.bindings && files.size()==spool.cached_files) {
        std::string buffer;
        Id ordinal=0;
        for (auto& [path,unit]:files) {
            if (spool.bindings && unit.priorFile!=unknown) {
                remap.at(unit.priorFile)=ordinal;
                ++kept;
            } else {
                // Equal file counts alone do not exclude a deletion paired
                // with an insertion. Only replacements have prior facts.
                if (!unit.priorFacts.size) sameFiles=false;
                buffer.clear();
                spool.append(unit.keys,buffer);
                collect(path,ordinal,buffer,reuseProviders,reverse);
                if (reverse && unit.calls.size) {
                    buffer.clear();
                    spool.append(unit.calls,buffer);
                    Reader calls{buffer};
                    while (!calls.empty()) consumers.emplace_back(calls.number(),ordinal);
                }
            }
            ++ordinal;
        }
    }

    // Patch a fixed file set directly. With renumbering, a legacy layout
    // or a prefix-width change, stream survivors in their new path order.
    std::string merge(size_t files,Text old,std::vector<Posting>& before,
                      std::vector<Posting>& fresh,bool dual) const {
        postings::canonicalize(fresh);
        if (dual && sameFiles) {
            postings::canonicalize(before);
            auto result=postings::patch(Directory(old,files,true),files,before,fresh);
            if (result) return std::move(*result);
        }
        auto end=fresh.end();
        size_t count=fresh.size();
        std::optional<Directory> prior;
        if (kept) {
            prior.emplace(old,remap.size(),dual);
            count+=prior->survivors(remap,kept);
        }
        postings::Encoder output(count,files,dual);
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
};
}

// Java and ES lexical calls carry the physical name even for a receiver
// without a lookup key. Capture it before binding can discard unknown sites.
static std::string call_keys(Text references) {
    Reader input{references};
    Writer names;
    while (!input.empty()) {
        input.take(3*sizeof(Id)); // caller, line, column
        names.number(bucket(input.text()));
        input.text(); // lexical key, possibly empty
        input.number(); // arity
    }
    return std::move(names.data);
}

// Keep exactly the keys that will be published by the sorted merge.
void capture_calls(Unit& unit,Spool& spool,Text path,Text references) {
    if (!references.empty() && resolution::typed_provider(path))
        unit.calls=spool.store(call_keys(references));
}

// C# publishes its method providers in symbols.cts, not bindings.ctb.
static bool same_providers(Text path,const Unit& old,const Unit& fresh) {
    if (!path.ends_with(".cs")) return old.provides==fresh.provides;
    size_t left=0,right=0;
    for (;;) {
        while (left<old.provides.size() && old.provides[left].starts_with("cs:m:")) ++left;
        while (right<fresh.provides.size() && fresh.provides[right].starts_with("cs:m:")) ++right;
        if (left==old.provides.size() || right==fresh.provides.size())
            return left==old.provides.size() && right==fresh.provides.size();
        if (old.provides[left++]!=fresh.provides[right++]) return false;
    }
}

// Retain old bucket identities while the hydrated keys are available.
// A later replacement can invalidate reuse even for earlier unchanged
// files, so keep all replaced rows until the whole transaction is known.
void check_postings(Spool& spool,const std::string& path,const Unit& old,
                    const Unit& fresh,Text packed) {
    if (!spool.bindings || mapped(spool).consumers.empty()) return;
    if (spool.reuseProviders) spool.reuseProviders=same_providers(path,old,fresh);
    for (auto& key:old.provides)
        if (indexed_provider(path,key)) spool.priorProviders.emplace_back(bucket(key),old.priorFile);
    for (auto& key:old.needs) spool.priorConsumers.emplace_back(bucket(key),old.priorFile);

    if (old.needs!=fresh.needs) spool.reuseConsumers=false;
    if (resolution::typed_provider(path)) {
        auto calls=call_keys(unpack(path,packed).references);
        if (spool.reuseConsumers && calls!=spool.load(fresh.calls)) spool.reuseConsumers=false;
        Reader input{calls};
        while (!input.empty()) spool.priorConsumers.emplace_back(input.number(),old.priorFile);
    }
}

// Validate both directories before accepting any input callbacks. Hash raw
// mapped bytes, without allocating another copy or opening every file.
void validate_bindings(Spool& spool,uint64_t check) {
    Text bytes=spool.bindings->view();
    if (bytes.size()<magic.size()+footer || (!bytes.starts_with(magic) && !bytes.starts_with(resolution::typed_magic)))
        throw std::runtime_error("invalid binding directory, rebuild with --incremental");
    auto tables=mapped(spool);
    Directory(tables.providers,spool.cached_files,!tables.consumers.empty()).validate();
    if (!tables.consumers.empty()) Directory(tables.consumers,spool.cached_files,true).validate();
    Reader tail{bytes.substr(bytes.size()-footer)};
    if (checksum(tail)!=check || checksum(tail)!=tables.check(check,bytes.substr(0,magic.size())))
        throw std::runtime_error("damaged or mismatched binding directory");
    spool.reuseProviders=spool.reuseConsumers=!tables.consumers.empty();
}

// Partial metadata updates always preserve both tables. A provider-only base
// stays provider-only until a fresh segmented build can index every caller.
WriteStats save_bindings(const fs::path& folder,const Options& options,const Files& files,Spool& spool) {
    auto& base=options.previous;
    BlockWriter output(folder/"bindings.ctb",base.empty()?base:base/"bindings.ctb");
    auto tables=mapped(spool);
    bool reverse=spool.relative && (!spool.bindings || !tables.consumers.empty());
    std::string providers,consumers;
    bool reuseProviders=spool.stable || spool.reuseProviders;
    bool rebuildConsumers=reverse && !spool.reuseConsumers;
    if (!reuseProviders || rebuildConsumers) {
        Changes changes(files,spool,reuseProviders,rebuildConsumers);
        if (!reuseProviders) {
            providers=changes.merge(files.size(),tables.providers,spool.priorProviders,changes.providers,reverse);
            tables.providers=providers;
        }
        if (rebuildConsumers) {
            consumers=changes.merge(files.size(),tables.consumers,spool.priorConsumers,changes.consumers,true);
            tables.consumers=consumers;
        }
    }
    auto version=format(files,spool,options);
    output.write(version.data(),version.size());
    tables.write(output);
    uint64_t tail[]{spool.factCheck,tables.check(spool.factCheck,version)};
    output.write(reinterpret_cast<const char*>(tail),sizeof(tail));
    return output.finish();
}

// Binary search directly in the mmap. The exact resolver sees all overloads,
// including ambiguous claims and files that export no graph vertex.
void candidates(const Spool& spool,Text key,std::set<Id>& result,Activity& stats) {
    ++stats.bindingLookups;
    auto tables=mapped(spool);
    Directory directory(tables.providers,spool.cached_files,!tables.consumers.empty());
    directory.lookup(bucket(key),spool.cached_files,result);
}

// Empty keys can occur on one side of a member insertion or deletion.
bool consumer_candidates(Spool& spool,Text key,std::set<Id>& priorFiles) {
    auto rows=mapped(spool).consumers;
    if (rows.empty()) return false;
    if (key.empty()) return true;
    ++spool.consumerLookups;
    auto before=priorFiles.size();
    Directory(rows,spool.cached_files,true).lookup(bucket(key),spool.cached_files,priorFiles);
    spool.consumerCandidates+=priorFiles.size()-before;
    return true;
}
}
