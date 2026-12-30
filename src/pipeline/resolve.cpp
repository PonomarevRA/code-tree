#include "generated.hpp"
#include "pipeline/stages.hpp"
#include "ordinals.hpp"
#include "graph/insertion.hpp"
#include "resolution/member_scope.hpp"
#include "resolution/csharp_slice.hpp"
#include "resolution/csharp_providers.hpp"
#include "resolution/csharp_catalog.hpp"
#include <optional>
#include "embedded.hpp"
#include "objects.hpp"
#include <unordered_set>

namespace ct::pipeline {
using namespace storage;
namespace {
struct Scope {
    std::unique_ptr<Resolver> cs,py=py_resolver(),extra=extra_resolver();
    explicit Scope(const Context& context):
        cs(cs_resolver({},[&context](Text path){ return context.assembly_scope(path); })) {}
    Resolver& engine(Text path) {
        if (path.ends_with(".cs")) return *cs;
        if (path.ends_with(".py")) return *py;
        return *extra;
    }
};

// Reuse the previous bindings of clean files while translating revision-local IDs.
void reuse(const Unit& unit,const Snapshot& old,const std::optional<Ordinals>& remap,Graph& graph) {
    for (Id i=0;i<unit.count;++i) {
        auto node=old.node(unit.old+i);
        for (Id j=0;j<node.count;++j) {
            auto call=old.call(node.first+j);
            Site site{call.line,call.column,std::string(old.text(call.name)),std::string(old.text(call.reason))};
            if (call.target==unknown) graph.nodes[i].unresolved.push_back(std::move(site));
            else {
                Id target=remap ? remap->translate(call.target) : call.target;
                graph.edges.push_back({i,target,std::move(site)});
            }
        }
    }
}

}

// The declaration pass stores no borrowed file data. A single structural
// edit can prebind a complete caller group after ordinal translation. Other
// dirty callers use the streaming pass when sparse discovery is unsafe.
void resolve(Files& files,Spool& spool,const Options& options,Activity& stats,const fs::path& folder,Bound& selected) {
    Scope scope(spool.context);
    auto objects=options.semantic?object_resolver():nullptr;
    auto modules=options.semantic?module_resolver(spool.context):nullptr;
    auto meta=metadata(files,options,spool);
    auto previous=std::move(spool.graph);
    // Keep the verified mapping pinned while both edge directories are replayed.
    bool segmented=options.segmented || (previous && previous->segmented());
    std::optional<Ordinals> remap;
    if (previous && selected.empty() && std::any_of(files.begin(),files.end(),
        [](const auto& entry){return !entry.second.dirty;})) remap.emplace();
    // A missing stable identity cannot be redirected by row position.
    // Rebind surviving callers even if a provider omitted a dependency key.
    auto removed=[&](const Vertex& node) {
        for (Id i=0;i<node.incoming;++i) {
            auto call=previous->call(previous->incoming(node.reverse+i));
            auto owner=previous->text(previous->node(call.source).file);
            auto file=files.find(std::string(owner));
            if (file!=files.end()) file->second.dirty=true;
        }
    };
    Id total=0;
    bool grammarInputs=false;
    std::unordered_set<Resolver*> active;
    // A replacement can keep the old file directory despite shifted node IDs.
    // Retain only its lexical keys until the caller set is final.
    bool single=remap && !spool.stable && spool.relative && spool.bindings && spool.symbols &&
                files.size()==spool.cached_files && stats.parsed==1 && !stats.deleted &&
                !options.languages && !options.syntax && !options.structure;
    Files::value_type* replacement=nullptr;
    for (auto& entry:files) {
        auto& [path,unit]=entry;
        if (options.semantic && generated::grammar(path)) grammarInputs=true;
        unit.base=total;
        if (single && resolution::typed_delta::comparable(unit)) replacement=&entry;
        else if (options.index) release_keys(unit,spool);
        if (uint64_t(total)+unit.count>=unknown) throw std::length_error("too many declarations");
        if (remap && unit.old!=unknown) {
            if (unit.stored_length || spool.stable) remap->append(unit.old,total,unit.count);
            else remap->replace(*previous,path,unit.old,total,unpack(path,spool.load(unit.slice)).nodes,removed);
        }
        total+=unit.count;
    }
    // The identity pass may also invalidate files earlier in path order.
    size_t dirtyCount=0;
    for (auto& [path,unit]:files) {
        if (!unit.dirty) continue;
        ++dirtyCount;
        // A structural edit can invalidate additional consumers through
        // graph edges or module membership after the dependency lookup.
        if (unit.lazy) {
            hydrate(path,unit,spool,options.semantic);
            release_keys(unit,spool);
        }
        active.insert(&scope.engine(path));
    }
    stats.decodedFiles=spool.decoded;
    // A grammar elsewhere in a mixed repository cannot affect ordinary C#
    // files. Generated callers still need the cross-language module index.
    bool csOnly=previous && !options.syntax && !options.languages &&
                active.size()==1 && active.contains(scope.cs.get());
    if (csOnly && grammarInputs) {
        for (const auto& [path,unit]:files) {
            if (unit.dirty && !unpack(path,spool.load(unit.slice)).modules.empty()) {
                csOnly=false;
                break;
            }
        }
    }
    if (replacement && dirtyCount==1) {
        auto translate=[&](Id id){ return remap->translate(id); };
        if (csOnly)
            selected=resolution::bind_csharp_member(files,*replacement,spool,*previous,stats,translate);
        else if (objects && modules && resolution::typed_provider(replacement->first))
            selected=resolution::bind_member(files,spool,*previous,stats,*scope.extra,*objects,*modules,translate);
    }
    if (replacement && options.index) release_keys(replacement->second,spool);
    std::vector<bool> methods;
    if (csOnly && selected.empty())
        methods=resolution::requested_methods(files,spool,*previous,stats);
    if (!methods.empty() && !options.structure) {
        resolution::CSharpCatalog catalog(spool,*previous,stats,methods);
        selected=catalog.bind(files);
    }
    // Only the changed file may have new bindings. An insertion keeps
    // the prior numeric tables intact until a further structural rewrite.
    if (replacement && dirtyCount==1 && selected.size()==1 &&
        (total==previous->size()+1 || previous->size()==total+1)) {
        auto& [path,group]=*selected.begin();
        auto& unit=files.at(path);
        if (unit.base==unit.old && unit.count==group.nodes.size() &&
            Insertion::publish(*previous,unit.base,group,folder,options.previous,meta,stats.graph)) {
            stats.bound=1;
            stats.selective=true;
            stats.reused=files.size()-1;
            return;
        }
    }
    auto declarations=[&](const Declare& emit) {
        for (auto& [path,unit]:files) {
            if (!selected.empty() || (csOnly && !path.ends_with(".cs"))) {
                if (unit.dirty) {
                    for (auto& node:selected.at(path).nodes) emit(node);
                } else {
                    for (Id i=0;i<unit.count;++i) {
                        auto n=previous->node(unit.old+i);
                        emit({path,n.line,n.column,std::string(previous->text(n.name)),
                            std::string(previous->text(n.kind)),std::string(previous->text(n.signature)),
                            std::string(previous->text(n.provider))});
                    }
                }
                continue;
            }
            if (unit.lazy) ++stats.summaryFiles;
            auto facts=unit.lazy?declarations_only(path,unit,*previous,methods):unpack(path,spool.load(unit.slice));
            for (auto& node:facts.nodes) emit(node);
            auto& resolver=scope.engine(path);
            if (active.contains(&resolver)) resolver.add(path,unit.base,facts);
            if (objects && !facts.objects.empty()) objects->add(path,unit.base,facts);
            if (modules && !csOnly) modules->add(path,unit.base,facts);
        }
    };
    auto cursor=files.begin();
    auto next=[&](Graph& graph) {
        if (cursor==files.end()) {
            // The last group owns its strings. Drop lookup tables before
            // allocating reverse edges, location indexes and codec buffers.
            objects.reset();
            modules.reset();
            scope.cs.reset();
            scope.py.reset();
            scope.extra.reset();
            remap.reset();
            return false;
        }
        auto& [path,unit]=*cursor++;
        // Only unresolved lists are needed here. Declarations are already frozen.
        graph.nodes.resize(unit.count);
        if (unit.dirty && !selected.empty()) {
            graph=std::move(selected.at(path));
            ++stats.bound;
        } else if (unit.dirty) {
            auto facts=unpack(path,spool.load(unit.slice));
            scope.engine(path).bind(path,unit.base,facts,graph);
            if (objects && !facts.objects.empty()) objects->bind(path,unit.base,facts,graph);
            if (modules) modules->bind(path,unit.base,facts,graph);
            else if (!facts.hardware.empty()) embedded::bind(facts,unit.base,graph);
            ++stats.bound;
        } else {
            reuse(unit,*previous,remap,graph);
            ++stats.reused;
        }
        return true;
    };
    stats.graph=publish_stream(folder,total,declarations,next,meta,options.previous,options.index,
                               segmented,previous.get(),&stats);
}

}
