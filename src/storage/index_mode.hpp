#pragma once
#include "languages/registry.hpp"
#include "fact_store.hpp"
#include "release.hpp"

namespace ct::storage::index_mode {
// A fixed eight-byte field replaces the concatenation of provider revisions.
// The first byte after the signature holds independent features, the second holds
// the CT_BLOCK_* mask and optional registry bit. No native struct layout is serialized.
enum Flag : unsigned {
    semantic=1, syntax=2, inferred=4, probability=8,
    incremental=16, relative=32, checkpoint=64, docs=128
};

// The segmented layout always carries both relative ordinals and manifest checkpoints.
constexpr unsigned segmented=relative|checkpoint;

// Emit the fixed signature and flags before the variable-length plugin manifest.
inline void write(Writer& header,const Options& options,const Spool& spool) {
    unsigned flags=0;
    if (options.semantic) flags|=semantic;
    if (options.syntax) flags|=syntax;
    if (options.infer) flags|=inferred;
    if (options.probabilistic) flags|=probability;
    if (options.incremental) {
        flags|=incremental;
        if (spool.relative) flags|=segmented;
    }
    if (options.documentation) flags|=docs;
    header.number(Id(index_signature.size()+2));
    header.data.append(index_signature);
    header.data+=char(flags);
    // The high bit introduces a checked registry descriptor.
    header.data+=char(options.structure | (options.languages?128:0));
    if (options.languages) header.text(options.languages->manifest());
}

// Read feature flags from input into options and retain the registry in spool.
// Inspection needs no plugins. Updates must match the registered languages.
// Reject unknown signatures and incompatible modes before opening sidecars.
inline void read(Reader& input,Options& options,Spool& spool,CacheUse use) {
    auto field=input.text();
    if (field.size()!=index_signature.size()+2 || !field.starts_with(index_signature))
        throw std::invalid_argument("index version changed, rebuild the index");
    auto flags=static_cast<unsigned char>(field[index_signature.size()]);
    auto modes=static_cast<unsigned char>(field.back());
    unsigned mask=modes&127;
    if ((mask & ~CT_BLOCK_ALL) || (mask && !(flags&semantic)) ||
        ((flags&syntax) && !(flags&semantic)) || ((flags&probability) && !(flags&inferred)) ||
        ((flags&(docs|segmented)) && !(flags&incremental)) ||
        (flags&segmented)!=(spool.graph->segmented()?segmented:0u))
        throw std::runtime_error("invalid index features");
    auto& manifest=spool.languageManifest;
    if (modes&128) manifest=input.text();
    else manifest.reset();
    if (use==CacheUse::update && (manifest.has_value()!=bool(options.languages) ||
        (manifest && *manifest!=options.languages->manifest())))
        throw std::invalid_argument("language registry changed, supply matching plugins or rebuild");
    if (use!=CacheUse::pack && bool(flags&syntax)!=bool(options.syntax))
        throw std::invalid_argument("syntax index requires matching local mode");
    options.semantic=flags&semantic;
    options.infer=flags&inferred;
    options.probabilistic=flags&probability;
    options.incremental=flags&incremental;
    options.documentation=flags&docs;
    options.structure=mask;
    spool.relative=flags&relative;
}
}
