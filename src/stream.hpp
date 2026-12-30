#pragma once
#include "snapshot.hpp"
#include "blocks.hpp"
#include <functional>
#include <istream>

namespace ct {
// File paths are normalized relative UTF-8. A deletion carries no body.
struct Change { File file; bool remove=false; };
using NextChange=std::function<bool(Change&)>;

// Optional syntax declarations are appended before the module anchor.
// Implementations must preserve existing positions and local ordinals.
struct Syntax {
    virtual ~Syntax()=default;
    // Local sessions can reuse per-body facts after checking edit boundaries.
    virtual class Methods* prepare(const File&,uint64_t) { return nullptr; }
    virtual void augment(const File& file,std::vector<Node>& nodes)=0;
};

class InputSummary;
class NativeTokenCache;
class Languages;
struct Options {
    std::vector<std::string> defines;
    fs::path previous;
    bool index=false, semantic=false, segmented=false;
    Syntax* syntax=nullptr;
    bool infer=false;
    bool documentation=false, incremental=false;
    uint32_t structure=0; // CT_BLOCK_* mask. Zero skips the optional pass.
    unsigned workers=1; // Native initial scan only. Updates and syntax sessions stay serial.
    // Optional caller-owned offset cache for serial semantic scans. Never stored on disk.
    NativeTokenCache* tokenCache=nullptr;
    bool probabilistic=false; // Separate learned profiles for unregistered inputs only.
    const Languages* languages=nullptr; // Borrowed for this ingest only.
    // Initial directory scans may report and omit unreadable text before registration.
    void (*onNonText)(Text path,Text reason)=nullptr;
    InputSummary* inputs=nullptr; // Caller owns this transaction's optional CLI inventory.
};
struct Activity {
    WriteStats graph,index,symbols,bindings,profile;
    size_t bindingLookups=0,callBlocks=0,nodeBlocks=0,reverseBlocks=0,locationBlocks=0;
    size_t consumerLookups=0,consumerCandidates=0;
    bool selective=false,patched=false;
    size_t decodedFiles=0,summaryFiles=0,reusedRecords=0;
    bool fastUpdate=false;
    size_t parsed=0, bound=0, reused=0, deleted=0, max_bytes=0;
    size_t reusedMethods=0;
};

// Pull one complete file per call. A new update reads unchanged facts from
// previous, never its sources. Throws on partial input or invalid cache data.
Activity ingest(NextChange next,const fs::path& folder,const Options& options={});
Activity stream(std::istream& input,const fs::path& folder,const Options& options={});
Activity directory(const fs::path& root,const fs::path& folder,const Options& options={});
std::string provider(Text path);
// Local sessions reuse the same folder filters and size limits as build.
bool source_entry(fs::recursive_directory_iterator& it,bool semantic,bool infer=false,const Languages* languages=nullptr);
bool text_candidate(const File& file);
File read_source(const fs::path& root,const std::string& path);

// The callback supplies one contiguous group of vertices at a time. Sources
// are local to the group and destinations are final global IDs, including
// forward references. The returned counts feed snapshot metadata.
struct Counts { Id nodes=0,edges=0,unresolved=0; };
// Declare every vertex once before emitting its calls. Keeping names next to
// signatures preserves front coding even for long-range references.
using Declare=std::function<void(const Node&)>;
using Declarations=std::function<void(const Declare&)>;
using NextGroup=std::function<bool(Graph&)>;
using Metadata=std::function<std::string(Counts)>;
// An update may borrow edge pages from a verified base pinned through publication.
// callBlocks and reverseBlocks count newly encoded pages, excluding borrowed pages.
WriteStats publish_stream(const fs::path& folder,Id total,Declarations declare,NextGroup next,Metadata meta,
                          const fs::path& previous={},bool indexed=false,bool segmented=false,
                          const Snapshot* base=nullptr,Activity* activity=nullptr);
}
