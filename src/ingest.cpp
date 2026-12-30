#include "pipeline/stages.hpp"
#include "input_summary.hpp"
#include "profile_store.hpp"
#include "archive_session.hpp"
#include "../include/code_tree.h"

namespace ct {
using namespace storage;

// Check the pinned revision and configuration before requesting any input.
// Errors leave both the previous graph and the destination untouched.
Activity ingest(NextChange next,const fs::path& destination,const Options& supplied) {
    auto folder=destination;
    if (folder.empty()) throw std::invalid_argument("empty destination");
    while (!folder.has_filename() && folder.has_relative_path()) folder=folder.parent_path();
    if (!ArchiveSession::writing(folder) && (fs::exists(folder) || fs::is_symlink(folder))) throw std::runtime_error("output exists");
    Options options=supplied;
    if (!options.workers || options.workers>8) throw std::invalid_argument("expected 1 to 8 workers");
    if (options.workers>1 && (options.syntax || !options.previous.empty()))
        throw std::invalid_argument("parallel scans require an initial native build");
    if (options.segmented && !options.incremental)
        throw std::invalid_argument("segmented reverse edges require --incremental");
    if (options.probabilistic) options.infer=options.index=true;
    if (options.incremental) options.index=true;
    if (options.index && options.documentation) options.incremental=true;
    Files files;
    Spool spool;
    Activity stats;
    spool.relative=options.segmented;
    if (!options.previous.empty()) {
        if (!options.defines.empty()) throw std::invalid_argument("update inherits the original defines");
        options.index=true;
        load_cache(options,spool);
        if (options.probabilistic) profile::load(options.previous,*spool.graph,spool);
    }
    for (auto& value:options.defines) {
        Text name=value;
        if (options.semantic && name.find('=')!=Text::npos) {
            auto end=name.find('=');
            auto literal=name.substr(end+1);
            if (literal.empty() || literal.size()>18 || literal.find_first_not_of("0123456789")!=Text::npos)
                throw std::invalid_argument("expected decimal define");
            name=name.substr(0,end);
        }
        if (name.empty() || name=="true" || name=="false" || (name[0]>='0' && name[0]<='9') ||
            name.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz_0123456789")!=Text::npos)
            throw std::invalid_argument("invalid compiler symbol");
    }
    if (options.structure & ~uint32_t(CT_BLOCK_ALL)) throw std::invalid_argument("unknown structure blocks");
    if (options.structure && !options.semantic) throw std::invalid_argument("structure requires semantic mode");
    if (options.tokenCache && (!options.semantic || options.workers!=1 || options.syntax))
        throw std::invalid_argument("native token cache requires serial native semantic mode");
    if (options.syntax && !options.semantic) throw std::invalid_argument("syntax requires semantic mode");
    pipeline::consume(std::move(next),options,files,spool,stats);
    // Sparse updates may only materialize one page, or none for an empty stream.
    if (options.inputs) {
        bool sameCount=spool.graph && (spool.partial() || (!stats.parsed && !stats.deleted));
        options.inputs->finish(sameCount?spool.cached_files:files.size());
    }
    stats.summaryFiles=spool.projectSummaries;
    stats.consumerLookups=spool.consumerLookups;
    stats.consumerCandidates=spool.consumerCandidates;
    pipeline::commit(files,spool,options,stats,folder);
    return stats;
}
}
