#include "fact_store.hpp"
#include "embedded.hpp"
#include "objects.hpp"
#include "resolution/dependency_scope.hpp"
#include "resolution/method_slice.hpp"
#include "resolution/csharp_catalog.hpp"
#include "storage/consumers.hpp"
#include "resolution/csharp_providers.hpp"

namespace ct::storage {
namespace {
using resolution::Entries;

// Materialize only the selected declaration payloads. A hash collision adds
// an extra provider, never a binding. The resolver still checks the full key.
Facts read(const Files::value_type& entry,Spool& spool,Activity& stats) {
    auto& [path,unit]=entry;
    if (!unit.lazy) return unpack(path,spool.load(unit.slice));
    ++stats.summaryFiles;
    return declarations_only(path,unit,*spool.graph);
}

// Project types matter for weak C# conversions even when the candidate and
// caller both use a type declared in an otherwise unrelated third file.
class Types {
    const Entries& entries;
    Spool& spool;
    Activity& stats;
    std::unordered_map<std::string,bool> answers;
public:
    Types(const Entries& entries,Spool& spool,Activity& stats):entries(entries),spool(spool),stats(stats) {}
    bool contains(Text name) {
        auto [it,fresh]=answers.try_emplace(std::string(name),false);
        if (!fresh) return it->second;
        std::set<Id> hits;
        candidates(spool,"cs:t:"+it->first,hits,stats);
        for (auto hit:hits) {
            auto& entry=*entries.at(hit);
            if (!entry.first.ends_with(".cs")) continue;
            auto facts=read(entry,spool,stats);
            if (facts.declarations.empty()) continue;
            Reader input{facts.declarations};
            for (Id n=input.number();n;--n) {
                if (input.text()==name) return it->second=true;
            }
        }
        return false;
    }
};

// C# indexes callers by dense ordinal. Other engines accept the stable old
// ordinal directly, so a large selected TS or Java family needs no ID copy.
struct Scope {
    std::unique_ptr<Resolver> cs,py,extra,objects,modules;
    std::vector<Id> targets;
    std::map<Id,Id> csBases;
    Types& types;
    const Context& context;
    explicit Scope(Types& types,const Options& options,const Context& context):types(types),context(context) {
        if (options.semantic) modules=module_resolver(context);
    }

    // Only initialize resolvers that contribute to this selected revision.
    void add(const Files::value_type& entry,const Facts& facts) {
        auto& [path,unit]=entry;
        if (path.ends_with(".cs")) {
            if (!cs) cs=cs_resolver([this](Text name){ return types.contains(name); },
                                    [this](Text path){ return context.assembly_scope(path); });
            Id base=Id(targets.size());
            if (unit.dirty) csBases.emplace(unit.old,base);
            cs->add(path,base,facts);
            for (Id i=0;i<unit.count;++i) targets.push_back(unit.old+i);
            return;
        }
        if (path.ends_with(".py")) {
            if (!py) py=py_resolver();
            py->add(path,unit.old,facts);
            return;
        }
        if (!extra) extra=extra_resolver();
        extra->add(path,unit.old,facts);
        if (!facts.objects.empty()) {
            if (!objects) objects=object_resolver();
            objects->add(path,unit.old,facts);
        }
        if (modules) modules->add(path,unit.old,facts);
    }

    // Preserve lexical, object and module pass order, including edge order.
    void bind(const Files::value_type& entry,Facts& facts,Graph& graph) const {
        auto& [path,unit]=entry;
        bool csharp=path.ends_with(".cs");
        Id base=csharp?csBases.at(unit.old):unit.old;
        graph.nodes.resize(facts.nodes.size());
        if (csharp) cs->bind(path,base,facts,graph);
        else if (path.ends_with(".py")) py->bind(path,base,facts,graph);
        else extra->bind(path,base,facts,graph);
        if (!facts.objects.empty()) objects->bind(path,base,facts,graph);
        if (modules) modules->bind(path,base,facts,graph);
        else if (!facts.hardware.empty()) embedded::bind(facts,base,graph);
        if (csharp)
            for (auto& edge:graph.edges) edge.target=targets.at(edge.target);
        for (size_t i=0;i<graph.nodes.size();++i)
            facts.nodes[i].unresolved=std::move(graph.nodes[i].unresolved);
        graph.nodes=std::move(facts.nodes);
    }
};

// Consume the compressed name permutation directly. The C# declaration
// scanner spells members as owner.name followed by generics or parameters.
// Extra substring matches are safe because the resolver compares full names.
void methods(const Facts& facts,const Entries& entries,Spool& spool,std::set<Id>& selected,Activity& stats) {
    std::set<std::pair<Text,Text>> queries;
    cs_queries(facts,[&](Text name,Text owner){ queries.emplace(name,owner); });
    auto& graph=*spool.graph;
    for (auto [name,owner]:queries) {
        ++stats.bindingLookups;
        std::string suffix;
        if (!owner.empty()) suffix=std::string(owner)+"."+std::string(name);
        for (Id node:spool.symbols->exact(graph,name,graph.size())) {
            auto n=graph.node(node);
            if (graph.text(n.provider)!="native-csharp") continue;
            if (!suffix.empty() && graph.text(n.signature).find(suffix)==Text::npos) continue;
            selected.insert(resolution::owner(entries,node));
        }
    }
}

// Preserve the streaming memory model for mass edits. This bounds the packed
// payload and number of changed groups held together, not process RSS.
bool within_budget(const Files& files) {
    size_t bytes=16u<<20,count=0;
    for (auto& [path,unit]:files) {
        if (!unit.dirty) continue;
        if (unit.slice.size>bytes || ++count>256) return false;
        bytes-=unit.slice.size;
    }
    return true;
}

// Source positions are not exported. An unchanged public surface alone does
// not prove that location pages can be reused.
bool same_node(const Snapshot& graph,Id id,const Node& n) {
    auto old=graph.node(id);
    return graph.text(old.file)==n.file &&
        graph.text(old.name)==n.name && graph.text(old.kind)==n.kind &&
        graph.text(old.signature)==n.signature && graph.text(old.provider)==n.provider;
}
}

// An empty result requests the existing conservative path. Index lookup is
// valid only when the complete export set and every file ordinal are stable.
Bound bind_selected(const Files& files,Spool& spool,const Options& options,Activity& stats) {
    if (!spool.stable || !spool.bindings || !within_budget(files)) return {};
    Entries entries;
    entries.reserve(files.size());
    resolution::CandidateScope scope;
    std::set<Id> selected;
    std::map<Id,Facts> dirty;
    for (auto& entry:files) {
        auto& unit=entry.second;
        Id ordinal=Id(entries.size());
        entries.push_back(&entry);
        if (!unit.dirty) continue;
        // Generated methods may depend on a grammar outside the language
        // candidate set. Use the cross-language module pass for this edit.
        for (auto& key:unit.needs)
            if (key.starts_with("grammar-origin:")) return {};
        dirty.emplace(ordinal,read(entry,spool,stats));
        selected.insert(ordinal);
    }
    resolution::MethodSlice methodsToKeep;
    if (dirty.size()==1 && spool.bindings->view().starts_with(resolution::typed_magic)) {
        auto& [id,facts]=*dirty.begin();
        const auto& [path,unit]=*entries.at(id);
        stats.reusedMethods=methodsToKeep.select(*entries[id],spool,facts,!options.syntax && !options.structure);
        if (methodsToKeep.only_positions()) {
            Bound result;
            auto& group=result[path];
            group.nodes=std::move(facts.nodes);
            methodsToKeep.restore(*spool.graph,unit.old,group);
            return result;
        }
    }
    for (auto& [id,facts]:dirty) {
        auto& [path,unit]=*entries.at(id);
        if (!scope.collect(*entries[id],facts,*spool.graph,entries,selected)) return {};
        bool cs=path.ends_with(".cs");
        if (!cs) {
            methodsToKeep.candidates_for_slice(facts,unit,spool,selected,stats);
            continue;
        }
        // A field's lexical receiver does not name its declared type.
        // Let the demand resolver discover virtual targets through the
        // field, including concrete leaves without a matching method.
        if (std::any_of(unit.needs.begin(),unit.needs.end(),
                [](Text key){ return key.starts_with("cs:f:"); })) {
            if (options.languages || options.syntax || options.structure) return {};
            for (const auto& item:dirty)
                if (!entries[item.first]->first.ends_with(".cs")) return {};
            auto keep=resolution::requested_methods(files,spool,*spool.graph,stats);
            resolution::CSharpCatalog catalog(spool,*spool.graph,stats,keep);
            return catalog.bind(files);
        }
        methods(facts,entries,spool,selected,stats);
        for (auto& key:unit.needs) {
            if (key.starts_with("cs:t:") || key.starts_with("cs:m:")) continue;
            if (key.starts_with("cs:h:")) {
                // A one-file slice cannot prove the base chain or enumerate
                // all applicable subclasses. Use the full declaration pass.
                std::set<Id> matches;
                candidates(spool,key,matches,stats);
                if (matches.empty())
                    candidates(spool,consumers::hierarchy_alias(key),matches,stats);
                if (!matches.empty()) return {};
            } else candidates(spool,key,selected,stats);
        }
    }
    // Lean imports and Rattle re-exports need transitive postings even with a plain CTBIND02
    // directory. A truncated closure must fall back to the streaming pass.
    bool routes=false;
    for (auto& [id,_]:dirty)
        if (entries[id]->first.ends_with(".rt") || entries[id]->first.ends_with(".lean")) { routes=true; break; }
    bool scoped=false;
    std::map<Id,Facts> loaded;
    if (routes || (scope.typed() && spool.bindings->view().starts_with(resolution::typed_magic))) {
        resolution::DependencyScope closure(spool,stats,selected);
        scoped=closure.expand(entries,dirty,loaded,[&](const auto& entry){ return read(entry,spool,stats); });
        if (routes && !scoped) return {};
    }
    Types types(entries,spool,stats);
    Scope indexes(types,options,spool.context);
    scope.visit(entries,selected,scoped,[&](Id id) {
        auto& entry=*entries.at(id);
        if (entry.second.dirty) indexes.add(entry,dirty.at(id));
        else if (auto cached=loaded.find(id);cached!=loaded.end()) {
            indexes.add(entry,cached->second);
            loaded.erase(cached);
        } else indexes.add(entry,read(entry,spool,stats));
    });
    Bound result;
    for (auto& [id,facts]:dirty) {
        auto& entry=*entries[id];
        auto& group=result[entry.first];
        indexes.bind(entry,facts,group);
        methodsToKeep.restore(*spool.graph,entry.second.old,group);
    }
    return result;
}

// File order is the same in the location table and the vertex table.
// Re-sort only a moved file. A module anchor may cross the first function
// even if the only edit was a leading blank line.
static bool relocate(const Snapshot& graph,Id base,const std::vector<Node>& nodes,CoordinateEdits& edits) {
    using Point=std::pair<Id,Id>;
    std::vector<std::pair<Point,Id>> order;
    order.reserve(nodes.size());
    for (Id i=0;i<nodes.size();++i) {
        const auto& n=nodes[i];
        if (!n.line || !n.column) return false;
        order.emplace_back(Point(n.line,n.column),base+i);
    }
    std::sort(order.begin(),order.end());
    for (Id i=0;i<order.size();++i) {
        if (i && order[i-1].first==order[i].first) return false;
        Id rank=base+i,previous=graph.location(rank);
        if (previous<base || previous-base>=nodes.size()) return false;
        if (previous!=order[i].second) edits.locations.emplace_back(rank,order[i].second);
    }
    return true;
}

// Redistribute sites inside a single file, preserving publish_stream's
// per-caller order and unresolved tails. A net shift would also renumber
// sites in untouched files, which requires the streaming writer.
static bool caller_ranges(const Graph& group,Id base,const Snapshot& graph,
                          std::vector<Id>& cursors,CoordinateEdits& edits) {
    if (group.nodes.empty()) return group.edges.empty();
    if (group.edges.size()>=unknown) return false;
    for (const auto& edge:group.edges) ++cursors.at(edge.source);
    size_t first=graph.node(base).first;
    size_t end=first;
    for (Id i=0;i<group.nodes.size();++i) {
        const auto& node=group.nodes[i];
        if (!same_node(graph,base+i,node)) return false;
        auto old=graph.node(base+i);
        if (old.first!=end) return false;
        end+=old.count;
        auto count=cursors[i]+node.unresolved.size();
        if (first>graph.sites() || count>graph.sites()-first) return false;
        if (first!=old.first || count!=old.count)
            edits.callers.push_back({base+i,Id(first),Id(count)});
        if (old.line!=node.line || old.column!=node.column)
            edits.positions.push_back({base+i,node.line,node.column});
        cursors[i]=Id(first);
        first+=count;
    }
    return first==end;
}

// Compare by absolute slot so a site changing only its owner is not skipped.
bool changed_calls(const Bound& groups,const Files& files,const Snapshot& graph,std::vector<CallPatch>& changes,
                   CoordinateEdits& coordinates) {
    for (auto& [path,group]:groups) {
        Id base=files.at(path).old;
        auto& positions=coordinates.positions;
        auto before=positions.size();
        std::vector<Id> cursors(group.nodes.size());
        if (!caller_ranges(group,base,graph,cursors,coordinates)) return false;
        auto compare=[&](Id local,Id target,const Site& site) {
            Id source=base+local;
            Id index=cursors[local]++;
            auto old=graph.call(index);
            if (old.source!=source || old.target!=target || old.line!=site.line || old.column!=site.column ||
                graph.text(old.name)!=site.name || graph.text(old.reason)!=site.reason)
                changes.push_back({index,{source,target,site}});
        };
        for (const auto& edge:group.edges) compare(edge.source,edge.target,edge.site);
        for (Id i=0;i<group.nodes.size();++i)
            for (const auto& site:group.nodes[i].unresolved) compare(i,unknown,site);
        if (positions.size()!=before && !relocate(graph,base,group.nodes,coordinates)) return false;
    }
    return true;
}
}
