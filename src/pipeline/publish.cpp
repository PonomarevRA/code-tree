#include "archive_session.hpp"
#include "pipeline/stages.hpp"
#include "profile_store.hpp"
#include <unistd.h>

namespace ct::pipeline {
using namespace storage;
namespace {
// Reuse verified bytes directly when there is no semantic change. Compare
// against the pinned mappings even if another writer replaced the base path.
WriteStats unchanged(const fs::path& destination,const fs::path& previous,codec::Range contents) {
    BlockWriter writer(destination,previous);
    contents.visit([&](Text part){ writer.write(part.data(),part.size()); });
    return writer.finish();
}

// A constants-only or documentation-only change may leave the entire graph
// unchanged except for its input manifest. Do not even initialize resolvers.
void publish_delta(Files& files,Spool& spool,const Options& options,Activity& stats,const fs::path& ready) {
    stats.decodedFiles=spool.decoded;
    Id next=0;
    if (spool.partial()) {
        if (!spool.sameFacts || !spool.stable) throw std::logic_error("incomplete binding directory");
        next=spool.preceding(spool.selected).nodeEnd;
        stats.reusedRecords=spool.cached_files-files.size();
    }
    for (auto& [path,unit]:files) {
        if (unit.stored_length && (spool.relative || unit.old==next)) ++stats.reusedRecords;
        if (uint64_t(next)+unit.count>=unknown) throw std::length_error("too many declarations");
        next+=unit.count;
    }
    if (spool.sameFacts && spool.graph && spool.graph->can_replace_metadata()) {
        auto& graph=*spool.graph;
        Counts counts{graph.size(),graph.edges(),graph.sites()-graph.edges()};
        auto json=spool.partial()?page_metadata(files,spool,options.semantic):metadata(files,options,counts);
        if (json.size()==graph.metadata().size()) {
            for (auto& [path,unit]:files) {
                if (unit.dirty) unit.base=unit.old;
                release_keys(unit,spool);
            }
            stats.fastUpdate=true;
            stats.reused=spool.partial()?spool.cached_files:files.size();
            stats.graph=graph.replace_metadata(ready,options.previous,json);
            return;
        }
    }
    auto selected=bind_selected(files,spool,options,stats);
    if (!selected.empty()) {
        stats.selective=true;
        auto& graph=*spool.graph;
        std::vector<CallPatch> edits;
        CoordinateEdits positions;
        Counts counts{graph.size(),graph.edges(),graph.sites()-graph.edges()};
        PatchStats pages;
        if (changed_calls(selected,files,graph,edits,positions) &&
            graph.patch_calls(ready,options.previous,metadata(files,options,counts),edits,pages,positions)) {
            for (auto& [path,unit]:files) {
                unit.base=unit.old;
                release_keys(unit,spool);
            }
            stats.patched=true;
            stats.bound=selected.size();
            stats.reused=files.size()-stats.bound;
            stats.graph=pages.graph;
            stats.callBlocks=pages.callBlocks;
            stats.nodeBlocks=pages.nodeBlocks;
            stats.reverseBlocks=pages.reverseBlocks;
            stats.locationBlocks=pages.locationBlocks;
            return;
        }
    }
    // Site counts or string pool order changed. The already bound groups are
    // still valid and can be streamed without rebuilding declaration tables.
    resolve(files,spool,options,stats,ready,selected);
}

}

// Reserve a private sibling for both artifacts. A failed stream never publishes
// a partial snapshot or exposes a new graph paired with an old incremental cache.
void commit(Files& files,Spool& spool,const Options& options,Activity& stats,const fs::path& folder) {
    auto encode=[&](const fs::path& ready) {
        if (spool.graph && !stats.parsed && !stats.deleted) {
            if (!ArchiveSession::writing(ready)) fs::create_directory(ready);
            stats.reused=spool.cached_files;
            stats.reusedRecords=spool.cached_files;
            if (spool.symbols) stats.symbols=unchanged(ready/"symbols.cts",options.previous/"symbols.cts",spool.symbols->encoded());
            if (spool.bindings) stats.bindings=unchanged(ready/"bindings.ctb",options.previous/"bindings.ctb",spool.bindings->view());
            if (spool.docs) unchanged(ready/"docs.ndjson",options.previous/"docs.ndjson",spool.docs->view());
            stats.graph=unchanged(ready/"graph.ctg",options.previous/"graph.ctg",spool.graph->range());
            stats.index=unchanged(ready/"facts.cti",options.previous/"facts.cti",spool.cache->view());
        } else {
            publish_delta(files,spool,options,stats,ready);
            if (options.documentation) write_docs(ready,options,files,spool);
            if (options.index) stats.index=save_cache(ready,options,files,spool);
            if (options.incremental) {
                stats.symbols=save_symbols(ready,options,files,spool);
                stats.bindings=save_bindings(ready,options,files,spool);
            }
        }
        if (options.probabilistic) stats.profile=profile::save(ready,options.previous,spool);
    };
    if (ArchiveSession::writing(folder)) return encode(folder);
    auto parent=folder.parent_path();
    if (!parent.empty()) fs::create_directories(parent);
    std::string pattern=(parent/".ct-stage-XXXXXX").string();
    if (!mkdtemp(pattern.data())) throw std::runtime_error("cannot create staging directory");
    fs::path stage=pattern;
    auto ready=stage/"snapshot";
    try {
        encode(ready);
        if (fs::exists(folder)) throw std::runtime_error("output exists");
        fs::rename(ready,folder);
    } catch (...) {
        std::error_code ignored;
        fs::remove_all(stage,ignored);
        throw;
    }
    std::error_code ignored;
    fs::remove(stage,ignored);
}
}
