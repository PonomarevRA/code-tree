#pragma once
#include "storage/spool.hpp"

namespace ct::storage {
struct Unit {
    Spool::Slice slice{},keys{},summary{},comments{};
    // Only replaced files use this borrowed slice during sparse rebinding.
    Spool::Slice priorFacts{},tags{};
    // Lexical member names for the reverse index, including unresolved calls.
    Spool::Slice calls{};
    Text priorTags;
    size_t tagBytes() const { return tags.size ? tags.size : priorTags.size(); }
    Text priorSummary,priorComments;
    // End of the original prefix-coded row in the pinned symbol directory.
    size_t directoryEnd=0;
    size_t stored_offset=0,stored_length=0;
    uint64_t fingerprint=0, exports=0, config=0;
    Id base=0, old=unknown, count=0, errors=0;
    Id priorFile=unknown; // Ordinal of an untouched file in the binding directory.
    bool dirty=true,objc=false,inferredV=false,lazy=false;
    std::vector<std::string> provides, needs;
};
using Files=std::map<std::string,Unit>;

// Internal wire and cache operations. Unit views are valid only while their
// Spool keeps the previous snapshot and directory mapped.
uint64_t hash(Text value,uint64_t state=14695981039346656037ULL);
std::string pack(const Facts& f);
Facts unpack(const std::string& path,Text data);
std::string summary(const Facts& f);
void strings(Writer& out,const std::vector<std::string>& keys);
void release_keys(Unit& unit,Spool& spool);
// Pack validates stored companions without requiring the original syntax engine.
enum class CacheUse { update,inspect,pack };
void load_cache(Options& options,Spool& spool,CacheUse use=CacheUse::update);
// Open one group for an existing source. Expand before wider edits or binding.
bool open_page(const Options&,Files&,Spool&,Text path);
void restore_settings(Spool&);
void expand_pages(const Options&,Files&,Spool&);
std::string page_metadata(const Files&,Spool&,bool semantic);
void inflate(const Options& options,Files& files,Spool& spool);
std::string hydrate(const std::string& path,Unit& unit,Spool& spool,bool semantic);
Facts declarations_only(const std::string& path,const Unit& unit,const Snapshot& graph,
                        const std::vector<bool>& methods={});
WriteStats save_cache(const fs::path& folder,const Options& options,const Files& files,Spool& spool);
WriteStats save_symbols(const fs::path& folder,const Options& options,const Files& files,Spool& spool);
void candidates(const Spool& spool,Text key,std::set<Id>& result,Activity& stats);
void validate_bindings(Spool& spool,uint64_t check);
WriteStats save_bindings(const fs::path& folder,const Options& options,const Files& files,Spool& spool);
using Bound=std::map<std::string,Graph>;
Bound bind_selected(const Files& files,Spool& spool,const Options& options,Activity& stats);
bool changed_calls(const Bound& groups,const Files& files,const Snapshot& graph,std::vector<CallPatch>& changes,
                   CoordinateEdits& coordinates);
void write_docs(const fs::path& folder,const Options& options,const Files& files,Spool& spool);
}
