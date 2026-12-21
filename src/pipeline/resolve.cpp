#include "generated.hpp"
#include "pipeline/stages.hpp"
#include "ordinals.hpp"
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

// The declaration pass stores no borrowed file data. A second pass binds only
// dirty callers, streaming each group into the block writer immediately.
void resolve(Files& files,Spool& spool,const Options& options,Activity& stats,const fs::path& folder,Bound& selected) {
    Scope scope(spool.context);
    auto objects=options.semantic?object_resolver():nullptr;
    auto modules=options.semantic?module_resolver(spool.context):nullptr;
    auto previous=std::move(spool.graph);
    // The final group releases the old mapping before publication completes.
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
    for (auto& [path,unit]:files) {
        if (options.semantic && generated::grammar(path)) grammarInputs=true;
        unit.base=total;
        if (options.index) release_keys(unit,spool);
        if (uint64_t(total)+unit.count>=unknown) throw std::length_error("too many declarations");
        if (remap && unit.old!=unknown) {
            if (unit.stored_length || spool.stable) remap->append(unit.old,total,unit.count);
            else remap->replace(*previous,path,unit.old,total,unpack(path,spool.load(unit.slice)).nodes,removed);
        }
        total+=unit.count;
    }
    // The identity pass may also invalidate files earlier in path order.
    for (auto& [path,unit]:files) {
        if (!unit.dirty) continue;
        // A structural edit can invalidate additional consumers through
        // graph edges or module membership after the dependency lookup.
        if (unit.lazy) {
            hydrate(path,unit,spool,options.semantic);
            release_keys(unit,spool);
        }
        active.insert(&scope.engine(path));
    }
    stats.decodedFiles=spool.decoded;
    // C# uses only C# declarations. With no dirty projects, module
    // imports or syntax additions, other languages need no resolver state.
    bool csOnly=previous && !grammarInputs && !options.syntax && active.size()==1 && active.contains(scope.cs.get());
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
            auto facts=unit.lazy?declarations_only(path,unit,*previous):unpack(path,spool.load(unit.slice));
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
            previous.reset();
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
    auto meta=[&](Counts c){ return metadata(files,options,c); };
    stats.graph=publish_stream(folder,total,declarations,next,meta,options.previous,options.index,segmented);
}

}
