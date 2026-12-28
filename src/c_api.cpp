#include "languages/registry.hpp"
#include "../include/code_tree.h"
#include "symbol_index.hpp"
#include "query.hpp"
#include "fragments/request.hpp"
#include "source_encoding.hpp"
#include "trace.hpp"
#include <cstdio>
#include <cstring>
#include <memory>
#include <sstream>

struct ct_flow {
    ct::trace::Session session;
};

struct ct_snapshot {
    ct::Snapshot graph;
    std::unique_ptr<ct::SymbolIndex> symbols;

    // Pin both mappings at open. Older graph-only snapshots use a linear lookup.
    explicit ct_snapshot(const ct::fs::path& root):graph(root) {
        if (ct::fs::exists(root/"symbols.cts"))
            symbols=std::make_unique<ct::SymbolIndex>(root,graph);
    }
};

namespace {
thread_local char diagnostic[512];
struct Cancelled { const char* message="input callback aborted"; };
constexpr uint32_t supported_flags=CT_SEMANTIC|CT_INFER|CT_DOCS|CT_STRUCTURE;
constexpr uint32_t supported_blocks=CT_BLOCK_ALL;

// Never allocate while handling an error, even when opening a large mapping fails.
template<class Action> int32_t guarded(Action action) noexcept {
    try {
        auto result=action();
        diagnostic[0]=0;
        return result;
    } catch (const Cancelled& e) {
        std::snprintf(diagnostic,sizeof diagnostic,"%s",e.message);
        return CT_ABORTED;
    } catch (const std::invalid_argument& e) {
        std::snprintf(diagnostic,sizeof diagnostic,"%s",e.what());
        return CT_INVALID;
    } catch (const std::exception& e) {
        std::snprintf(diagnostic,sizeof diagnostic,"%s",e.what());
    } catch (...) {
        std::snprintf(diagnostic,sizeof diagnostic,"unexpected native exception");
    }
    return CT_ERROR;
}

// Reject invalid arguments before dereferencing any caller-provided storage.
void require(bool valid,const char* message) {
    if (!valid) throw std::invalid_argument(message);
}

ct_view view(ct::Text text) { return {text.data(),text.size()}; }

// Copy before the next IDE callback can recycle the borrowed input buffer.
ct::trace::Loader flow_reader(ct_flow_read read,void* context) {
    return [read,context](ct::Text path) {
        ct_view bytes{};
        if (read(context,view(path),&bytes)!=CT_OK) throw Cancelled{};
        require(bytes.data || !bytes.size,"missing flow input buffer");
        require(bytes.size<=ct::encoding::max_bytes,"source exceeds 16 MiB");
        return std::string(bytes.data?bytes.data:"",bytes.size);
    };
}

// Validate the size before copying. The core checks the path and source encoding.
bool pull(ct_next next,void* context,ct::Change& item) {
    ct_change input{};
    int32_t status=next(context,&input);
    if (!status) return false;
    if (status!=1) throw Cancelled{};
    require(input.path && (input.data || !input.size),"missing change buffer");
    require(input.operation==CT_PUT || input.operation==CT_DELETE,"invalid operation");
    require(input.size<=16*1024*1024,"source exceeds 16 MiB");
    item.remove=input.operation==CT_DELETE;
    require(!item.remove || !input.size,"deletion has a body");
    item.file.path=input.path;
    if (input.size) item.file.text.assign(input.data,input.size);
    return true;
}

// Preserve graph order and cap the scan on unindexed snapshots at the extra hit.
std::vector<ct::Id> exact(const ct_snapshot& snapshot,ct::Text name,size_t limit) {
    const auto& graph=snapshot.graph;
    if (snapshot.symbols) return snapshot.symbols->exact(graph,name,limit);
    std::vector<ct::Id> result;
    for (ct::Id id=0;id<graph.size() && result.size()<limit;++id)
        if (graph.text(graph.node(id).name)==name) result.push_back(id);
    return result;
}

// A compact ID only has meaning inside the snapshot that supplied it.
ct::Vertex node(const ct_snapshot* snapshot,uint32_t id) {
    require(snapshot && id<snapshot->graph.size(),"invalid node");
    return snapshot->graph.node(id);
}

// Single and range reads expose identical snapshot-local ordinals and strings.
ct_node node_view(const ct::Snapshot& graph,ct::Vertex n) {
    return {n.line,n.column,n.count,n.incoming,view(graph.text(n.file)),view(graph.text(n.name)),
            view(graph.text(n.kind)),view(graph.text(n.signature)),view(graph.text(n.provider))};
}

// Check the whole range before writing. Avoid wrapping first + count.
void check_range(uint32_t first,size_t count,uint32_t limit) {
    require(count && count<=10000 && first<limit && count<=limit-first,"invalid graph range");
}

// Both direct lookups and shortest paths borrow the same snapshot strings.
ct_site site_view(const ct::Snapshot& graph,ct::Id slot) {
    auto site=graph.call(slot);
    return {site.source,site.target,site.line,site.column,view(graph.text(site.name)),
            view(graph.text(site.reason))};
}

// Keep the ABI values independent of the C++ enum layout.
uint32_t path_status(ct::PathStatus status) {
    switch (status) {
        case ct::PathStatus::found: return CT_PATH_FOUND;
        case ct::PathStatus::no_path: return CT_PATH_NONE;
        case ct::PathStatus::depth_exhausted: return CT_PATH_DEPTH_EXHAUSTED;
        case ct::PathStatus::budget_exhausted: return CT_PATH_BUDGET_EXHAUSTED;
    }
    throw std::runtime_error("invalid path status");
}
}

extern "C" {
uint32_t ct_abi_version(void) { return CT_ABI_VERSION; }
uint32_t ct_supported_flags(void) { return supported_flags; }
uint32_t ct_supported_blocks(void) { return supported_blocks; }
const char* ct_last_error(void) { return diagnostic; }
void ct_close(ct_snapshot* snapshot) { delete snapshot; }
void ct_flow_close(ct_flow* flow) { delete flow; }

// Pin a snapshot independently from the ordinary graph-only handle.
int32_t ct_flow_open(const char* snapshot,const char* root,ct_flow_read read,
                     void* context,ct_flow** out) {
    return guarded([&] {
        require(out,"missing flow handle output");
        *out=nullptr;
        require(snapshot && *snapshot,"missing snapshot");
        require((root && *root && !read) || (!root && read),"supply either root or read");
        auto loader=root?ct::trace::directory_loader(root):flow_reader(read,context);
        *out=new ct_flow{{snapshot,std::move(loader)}};
        return CT_OK;
    });
}

// Finish serialization before publishing. Neither a stale file nor a bad
// point later in a multi-root query should expose a truncated document.
int32_t ct_flow_query(ct_flow* flow,const char* const* points,size_t count,
                      uint32_t direction,size_t budget,ct_flow_write write,void* context) {
    return guarded([&] {
        require(flow && points && write,"missing flow query argument");
        require(count && count<=64,"expected 1..64 flow points");
        require(budget && budget<=100000,"expected flow budget 1..100000");
        ct::trace::Request request;
        switch (direction) {
            case CT_FLOW_BACKWARD: request.direction=ct::trace::Direction::backward; break;
            case CT_FLOW_FORWARD: request.direction=ct::trace::Direction::forward; break;
            case CT_FLOW_BOTH: request.direction=ct::trace::Direction::both; break;
            default: throw std::invalid_argument("invalid flow direction");
        }
        request.budget=budget;
        for (size_t i=0;i<count;++i) {
            require(points[i] && *points[i],"missing flow point");
            ct::Text point(points[i]);
            require(point.size()<=4096+22,"flow point too long");
            ct::check_utf8(point);
            request.points.emplace_back(point);
        }
        std::ostringstream json;
        json.exceptions(std::ios::badbit|std::ios::failbit);
        flow->session.query(request,json);
        if (write(context,view(json.view()))!=CT_OK) throw Cancelled{"output callback aborted"};
        return CT_OK;
    });
}

// Recognition borrows both inputs only for this call. Keep stale results
// out of callers that reuse the same record for multiple fragments.
int32_t ct_detect_language(ct_view fragment,ct_view context,ct_detection* result) {
    return guarded([&] {
        require(result,"expected detection output");
        *result={};
        require((fragment.data || !fragment.size) && (context.data || !context.size),
                "missing detection input");
        require(fragment.size<=16384 && context.size<=256,"detection input too large");
        auto match=ct::fragments::recognize({fragment.data?fragment.data:"",fragment.size},
                                             {context.data?context.data:"",context.size});
        *result={view(match.language),view(match.reason),match.score};
        return CT_OK;
    });
}

int32_t ct_ingest(const char* destination,const char* previous,uint32_t flags,
                  ct_next next,void* context) {
    // The original zero-flags update inherits the entire saved configuration.
    const ct_options config{sizeof(ct_options),flags,0};
    return ct_ingest_ex(destination,previous,flags?&config:nullptr,next,context);
}

int32_t ct_ingest_ex(const char* destination,const char* previous,const ct_options* config,
                     ct_next next,void* context) {
    return ct_ingest_languages(destination,previous,config,next,context,nullptr,0);
}

int32_t ct_ingest_languages(const char* destination,const char* previous,const ct_options* config,
                            ct_next next,void* context,const ct_language* languages,size_t count) {
    return guarded([&] {
        require(destination && *destination && next,"expected destination and callback");
        require(count<=128 && (!count || languages),"invalid language array");
        ct::Languages registry;
        for (size_t i=0;i<count;++i) registry.add(languages[i]);
        ct::Options options;
        options.languages=registry.active();
        if (previous) {
            require(*previous && !config,"updates need a base and inherit options");
            options.previous=previous;
        } else {
            // Inspect only the known prefix before consuming a non-replayable stream.
            require(!config || config->size>=sizeof(ct_options),"ct_options too small");
            uint32_t flags=config?config->flags:0;
            uint32_t blocks=config?config->blocks:0;
            require(!(flags & ~supported_flags),"unsupported flags");
            require(!(blocks & ~supported_blocks),"unsupported structural blocks");
            require(!blocks || !(flags & CT_STRUCTURE),"choose CT_STRUCTURE or explicit blocks");
            options.incremental=true;
            options.structure=(flags & CT_STRUCTURE)?supported_blocks:blocks;
            options.semantic=(flags & CT_SEMANTIC) || options.structure;
            options.infer=flags&CT_INFER;
            options.documentation=flags&CT_DOCS;
        }
        ct::ingest([&](ct::Change& item){ return pull(next,context,item); },destination,options);
        return CT_OK;
    });
}

int32_t ct_open(const char* directory,ct_snapshot** out) {
    return guarded([&] {
        require(out,"missing handle output");
        *out=nullptr;
        require(directory && *directory,"missing directory");
        *out=new ct_snapshot(directory);
        return CT_OK;
    });
}

int32_t ct_verify(const ct_snapshot* snapshot) {
    return guarded([&] {
        require(snapshot,"missing handle");
        snapshot->graph.verify();
        return CT_OK;
    });
}

int32_t ct_get_info(const ct_snapshot* snapshot,ct_info* out) {
    return guarded([&] {
        require(snapshot && out,"expected handle and info output");
        const auto& graph=snapshot->graph;
        *out={graph.size(),graph.edges(),graph.sites(),view(graph.metadata())};
        return CT_OK;
    });
}

int32_t ct_exact(const ct_snapshot* snapshot,const char* name,uint32_t* ids,
                 size_t capacity,size_t* count) {
    return guarded([&] {
        require(snapshot && name && ids && count,"missing lookup argument");
        require(capacity && capacity<=10000,"expected 1..10000 slots");
        ct::check_utf8(name);
        auto found=exact(*snapshot,name,capacity+1);
        *count=std::min(capacity,found.size());
        std::copy_n(found.begin(),*count,ids);
        return found.size()>capacity ? CT_MORE : CT_OK;
    });
}

int32_t ct_get_node(const ct_snapshot* snapshot,uint32_t id,ct_node* out) {
    return guarded([&] {
        require(out,"missing node output");
        auto n=node(snapshot,id);
        *out=node_view(snapshot->graph,n);
        return CT_OK;
    });
}

// Read a contiguous declaration range without allocating a second graph.
int32_t ct_get_nodes_v1(const ct_snapshot* snapshot,uint32_t first,size_t count,ct_node* out) {
    return guarded([&] {
        require(snapshot && out,"missing handle or node buffer");
        const auto& graph=snapshot->graph;
        check_range(first,count,graph.size());
        for (size_t i=0;i<count;++i)
            out[i]=node_view(graph,graph.node(ct::Id(first+i)));
        return CT_OK;
    });
}

// Verified sites already follow caller order. Avoid reloading the caller per
// site and use the same provider-specific relation rules as the CLI export.
int32_t ct_get_sites_v1(const ct_snapshot* snapshot,uint32_t first,size_t count,ct_site_fact_v1* out) {
    return guarded([&] {
        require(snapshot && out,"missing handle or site buffer");
        const auto& graph=snapshot->graph;
        check_range(first,count,graph.sites());
        for (size_t i=0;i<count;++i) {
            auto site=site_view(graph,ct::Id(first+i));
            ct_view relation{};
            if (site.target!=CT_UNRESOLVED)
                relation=view(ct::edge_relation({site.reason.data,site.reason.size}));
            out[i]={site,relation};
        }
        return CT_OK;
    });
}

int32_t ct_get_site(const ct_snapshot* snapshot,uint32_t id,uint32_t direction,
                    uint32_t index,ct_site* out) {
    return guarded([&] {
        require(out,"missing site output");
        auto n=node(snapshot,id);
        const auto& graph=snapshot->graph;
        // Only the reverse index stores a reference to the original call row.
        size_t slot;
        if (direction==CT_INCOMING) {
            require(index<n.incoming,"invalid incoming index");
            size_t reverse=size_t(n.reverse)+index;
            if (reverse>=graph.reverse_slots()) throw std::runtime_error("invalid reverse reference");
            slot=graph.incoming(ct::Id(reverse));
        } else {
            require(direction==CT_OUTGOING && index<n.count,"invalid direction or outgoing index");
            slot=size_t(n.first)+index;
        }
        if (slot>=graph.sites()) throw std::runtime_error("invalid site reference");
        *out=site_view(graph,ct::Id(slot));
        return CT_OK;
    });
}

// Report search limits separately from the caller's output capacity.
// A zero-sized buffer can measure the exact number of sites to allocate.
int32_t ct_shortest_path(const ct_snapshot* snapshot,uint32_t start,uint32_t goal,
                         uint32_t direction,size_t depth,size_t budget,
                         ct_site* path,size_t capacity,ct_path_result* result) {
    return guarded([&] {
        require(snapshot && result && (path || !capacity),"missing path argument");
        require(depth<=10000 && budget && budget<=10000,"invalid path depth or budget");
        ct::PathRequest request;
        request.depth=depth;
        request.budget=budget;
        switch (direction) {
            case CT_PATH_FORWARD: request.direction=ct::PathDirection::forward; break;
            case CT_PATH_REVERSE: request.direction=ct::PathDirection::reverse; break;
            case CT_PATH_BOTH: request.direction=ct::PathDirection::both; break;
            default: throw std::invalid_argument("invalid path direction");
        }
        const auto& graph=snapshot->graph;
        auto found=ct::shortest_path(graph,start,goal,request);
        *result={path_status(found.status),found.slots.size(),found.examined};
        size_t count=std::min(capacity,found.slots.size());
        for (size_t i=0;i<count;++i) path[i]=site_view(graph,found.slots[i]);
        return count<found.slots.size() ? CT_MORE : CT_OK;
    });
}

int32_t ct_stable_id(const ct_snapshot* snapshot,uint32_t id,char out[CT_STABLE_SIZE]) {
    return guarded([&] {
        require(out && snapshot && id<snapshot->graph.size(),"invalid stable ID request");
        auto key=ct::stable_id(snapshot->graph,id);
        if (key.size()+1!=CT_STABLE_SIZE) throw std::runtime_error("invalid stable ID size");
        std::memcpy(out,key.c_str(),CT_STABLE_SIZE);
        return CT_OK;
    });
}

// Search only the matching name range when symbols.cts is present.
// A collision cannot be disambiguated from the supplied information.
int32_t ct_find_stable(const ct_snapshot* snapshot,const char* name,const char* stable,uint32_t* out) {
    return guarded([&] {
        require(snapshot && name && stable && out,"missing stable lookup argument");
        *out=CT_UNRESOLVED;
        ct::check_utf8(name);
        ct::Text key(stable);
        require(key.size()==CT_STABLE_SIZE-1 && key.find_first_not_of("0123456789abcdef")==ct::Text::npos,
                "expected 32 lowercase hex digits");
        auto candidates=exact(*snapshot,name,snapshot->graph.size());
        *out=ct::find_stable(snapshot->graph,candidates,key);
        return CT_OK;
    });
}
}
