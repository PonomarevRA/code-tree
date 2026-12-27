#include "impact_changes.hpp"
#include "archive_session.hpp"
#include "storage/page_reader.hpp"
#include <optional>

namespace ct {
namespace {
constexpr auto required="changed-files requires two native --incremental snapshots";

// Validate each generation with the update reader. The temporary archive
// session can close once the mappings hold their own references.
void open_index(Options& options,storage::Spool& spool,size_t cacheBytes) {
    const auto& path=options.previous;
    if (fs::is_regular_file(fs::symlink_status(path))) {
        ArchiveView view(path,cacheBytes);
        if (!view.contains("facts.cti")) throw std::invalid_argument(required);
        ArchiveSession session(&view,path);
        storage::load_cache(options,spool,storage::CacheUse::inspect);
    } else {
        if (!fs::is_regular_file(path/"facts.cti")) throw std::invalid_argument(required);
        storage::load_cache(options,spool,storage::CacheUse::inspect);
    }
    if (!options.incremental) throw std::invalid_argument(required);
}

// Decode one directory row at a time. Keep only the two companion mappings
// after validation, releasing graph, bindings and compressed facts before
// opening the next snapshot.
class Directory {
    std::unique_ptr<SymbolIndex> symbols;
    std::unique_ptr<Mapping> documentation;
    Reader rows,docs;
    size_t files=0,nodes=0,base=0;
    bool relative=false;
public:
    Options options;
    std::optional<std::string> languageManifest;
    std::string path;
    uint64_t fingerprint=0,config=0;

    // Open folder with the archive budget cacheBytes and retain the verified
    // directory. Copy the registry before the local spool unmaps the fact cache.
    Directory(const fs::path& folder,size_t cacheBytes) {
        options.previous=folder;
        storage::Spool spool;
        open_index(options,spool,cacheBytes);
        if (spool.languageManifest) languageManifest.emplace(*spool.languageManifest);
        symbols=std::move(spool.symbols);
        documentation=std::move(spool.docs);
        rows.data=spool.directory;
        if (documentation) docs.data=documentation->view();
        files=spool.cached_files;
        nodes=spool.graph->size();
        relative=spool.relative;
    }

    // The current path is also the prefix dictionary for the next row.
    // Check that both streams terminate precisely at the declared file count.
    bool advance() {
        if (!files) {
            rows.end();
            docs.end();
            if (base!=nodes) throw std::runtime_error("incomplete file directory");
            return false;
        }
        auto next=SymbolIndex::path(rows,path);
        if (next<=path) throw std::runtime_error("unordered file directory");
        storage::Unit unit;
        storage::read_summary(unit,rows,docs,base,options.semantic,relative);
        if (unit.count>nodes-base) throw std::runtime_error("bad file ordinal");
        base+=unit.count;
        --files;
        path=std::move(next);
        fingerprint=unit.fingerprint;
        config=unit.config;
        return true;
    }
};

// Reject differing analysis profiles before comparing paths in left and right.
// Encoding and documentation options may vary without changing the analysis.
void require_compatible(const Directory& left,const Directory& right) {
    if (left.languageManifest!=right.languageManifest)
        throw std::invalid_argument("changed-files requires a matching language registry");
    const auto& a=left.options;
    const auto& b=right.options;
    if (a.semantic!=b.semantic || a.infer!=b.infer || a.probabilistic!=b.probabilistic ||
        a.structure!=b.structure || a.defines!=b.defines)
        throw std::invalid_argument("changed-files requires matching analysis options and defines");
}
}

// Merge in source order, including zero-declaration files and either tail.
std::vector<std::string> changed_files(const fs::path& before,const fs::path& after,size_t cacheBytes) {
    Directory left(before,cacheBytes),right(after,cacheBytes);
    require_compatible(left,right);
    std::vector<std::string> result;
    bool old=left.advance(),fresh=right.advance();
    while (old || fresh) {
        if (!fresh || (old && left.path<right.path)) {
            result.push_back(left.path);
            old=left.advance();
        } else if (!old || right.path<left.path) {
            result.push_back(right.path);
            fresh=right.advance();
        } else {
            if (left.fingerprint!=right.fingerprint || left.config!=right.config)
                result.push_back(left.path);
            old=left.advance();
            fresh=right.advance();
        }
    }
    return result;
}
}
