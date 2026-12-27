#include "proof_slice.hpp"
#include <ostream>

namespace ct {
namespace {

// Preserve the public file:line:column key even when paths contain colons.
// Exact names can be used without a separate symbol index on graph-only inputs.
Id select_root(const Snapshot& graph,Text target) {
    if (target.empty()) return unknown;
    if (target.find(':')!=Text::npos) return graph.find(target);
    Id found=unknown;
    for (Id id=0;id<graph.size();++id) {
        if (graph.text(graph.node(id).name)!=target) continue;
        if (found!=unknown)
            throw std::invalid_argument("ambiguous proof target, use file:line:column");
        found=id;
    }
    if (found==unknown) throw std::invalid_argument("unknown proof target");
    return found;
}

struct Incoming {
    Id sites=0,users=0,last=unknown,firstSite=unknown;

    // Consume an uninterrupted row per source. A repeated target within the
    // row has another site, even if other targets intervene.
    void add(Id source,Id site) {
        if (!sites) firstSite=site;
        ++sites;
        if (last!=source) {
            last=source;
            ++users;
        }
    }
};

struct Selection {
    size_t nodeCount=0,usesSites=0,selfSites=0,unresolvedSites=0,probes=0;
    bool complete=true,hasCycle=false;
    std::vector<Id> nodes,links,unresolved;

    // Save only offsets into the pinned snapshot. No source text is copied.
    void observe(Id source,Id target,Id site,size_t limit,bool keepLinks) {
        if (target==unknown) {
            ++unresolvedSites;
            if (unresolved.size()<limit) unresolved.push_back(site);
        } else {
            ++usesSites;
            if (target==source) ++selfSites;
            if (keepLinks && links.size()<limit) links.push_back(site);
        }
    }
};

// In slice mode the index stores one word per site, in original site order.
// graph.size() marks a known non-uses link and is distinct from unknown.
struct Index {
    std::vector<Incoming> incoming;
    std::vector<Id> offsets,targets;
};

// Count snapshot users in source order and validate forward endpoints before
// using them as indices. Only a targeted search needs random row access later.
Index scan(const Snapshot& graph,bool targeted,Selection& result,size_t budget,size_t limit) {
    Index index;
    index.incoming.resize(graph.size());
    if (targeted) {
        index.offsets.reserve(size_t(graph.size())+1);
        index.targets.reserve(graph.sites());
    } else result.nodeCount=graph.size();

    Id site=0,unresolved=0;
    for (Id source=0;source<graph.size();++source) {
        auto node=graph.node(source);
        if (node.first!=site || node.count>graph.sites()-site)
            throw std::runtime_error("invalid proof site range");
        if (targeted) index.offsets.push_back(site);
        Id end=site+node.count;
        for (;site<end;++site) {
            if (!targeted && result.probes==budget) {
                result.complete=false;
                return index;
            }
            auto call=graph.call(site);
            Id target=call.target;
            if (call.source!=source || (target!=unknown && target>=graph.size()))
                throw std::runtime_error("invalid proof endpoint");
            if (target==unknown) ++unresolved;
            else if (graph.text(call.reason)=="uses") index.incoming[target].add(source,site);
            else target=graph.size();

            if (targeted) index.targets.push_back(target);
            else {
                ++result.probes;
                if (target!=graph.size()) result.observe(source,target,site,limit,false);
            }
        }
    }
    if (site!=graph.sites() || site-unresolved!=graph.edges())
        throw std::runtime_error("invalid proof site totals");
    if (targeted) index.offsets.push_back(site);
    return index;
}

enum Color : uint8_t { unseen,active,finished };
struct Frame { Id source,next; };

// An edge to an active ancestor closes a cycle. An edge to a finished node
// can share a dependency across branches without making a cycle.
std::vector<Color> traverse(const Index& index,Id root,Selection& result,size_t budget,size_t limit) {
    std::vector<Color> color(index.incoming.size(),unseen);
    std::vector<Frame> stack;
    auto enter=[&](Id source) {
        color[source]=active;
        stack.push_back({source,index.offsets[source]});
        ++result.nodeCount;
        if (result.nodes.size()<limit) result.nodes.push_back(source);
    };
    enter(root);
    while (!stack.empty()) {
        Id source=stack.back().source;
        if (stack.back().next==index.offsets[source+1]) {
            color[source]=finished;
            stack.pop_back();
            continue;
        }
        if (result.probes==budget) {
            result.complete=false;
            break;
        }
        ++result.probes;
        Id site=stack.back().next++;
        Id target=index.targets[site];
        if (target==color.size()) continue;
        result.observe(source,target,site,limit,true);
        if (target==unknown) continue;
        if (color[target]==active) result.hasCycle=true;
        if (color[target]==unseen) enter(target);
    }
    return color;
}

// Count only after a complete traversal. DFS interleaves callers, so replay
// the selected rows in order to count each source once per target.
std::vector<Incoming> count_local(const Index& index,const std::vector<Color>& color) {
    std::vector<Incoming> result(color.size());
    for (Id source=0;source<color.size();++source) {
        if (color[source]!=finished) continue;
        for (Id site=index.offsets[source];site<index.offsets[source+1];++site) {
            Id target=index.targets[site];
            if (target<color.size()) result[target].add(source,site);
        }
    }
    return result;
}

struct SingleUse {
    size_t oneSite=0,oneUser=0;
    std::vector<Id> examples;
};

// Lean normalizes both lemma and theorem to lean-theorem. A sole self-use
// has no external consumer. A selected root is never its own intermediate.
SingleUse classify(const Snapshot& graph,const std::vector<Incoming>& counts,Id root,size_t limit) {
    SingleUse result;
    for (Id id=0;id<counts.size();++id) {
        const auto& count=counts[id];
        if (id==root || count.users!=1 || count.last==id) continue;
        if (graph.text(graph.node(id).kind)!="lean-theorem") continue;
        ++result.oneUser;
        if (count.sites!=1) continue;
        ++result.oneSite;
        if (result.examples.size()<limit) result.examples.push_back(id);
    }
    return result;
}

// Print snapshot counts alongside local counts to expose external users.
void write_global_counts(std::ostream& out,const Incoming& count) {
    out << R"(,"snapshotSites":)" << count.sites << R"(,"snapshotUsers":)" << count.users;
}

// Keep declaration coordinates separate from the location of a use.
void write_node(std::ostream& out,const Snapshot& graph,Id id,
                const Incoming* global=nullptr,const Incoming* local=nullptr) {
    auto node=graph.node(id);
    out << R"({"id":)" << quote(graph.key(id)) << R"(,"name":)" << quote(graph.text(node.name))
        << R"(,"kind":)" << quote(graph.text(node.kind)) << R"(,"file":)" << quote(graph.text(node.file))
        << R"(,"line":)" << node.line << R"(,"column":)" << node.column;
    if (global) {
        if (local) out << R"(,"sites":)" << local->sites << R"(,"users":)" << local->users;
        else out << R"(,"sites":null,"users":null)";
        write_global_counts(out,*global);
    }
    out << '}';
}

// Each retained example supplies the single source and its exact site.
void write_singles(std::ostream& out,const Snapshot& graph,const SingleUse& singles,
                   const std::vector<Incoming>& counts,const std::vector<Incoming>& global) {
    out << R"({"oneSite":)" << singles.oneSite << R"(,"oneUser":)" << singles.oneUser
        << R"(,"oneUserMultipleSites":)" << singles.oneUser-singles.oneSite
        << R"(,"examplesTruncated":)" << (singles.examples.size()<singles.oneSite?"true":"false")
        << R"(,"examples":[)";
    bool first=true;
    for (Id id:singles.examples) {
        if (!first) out << ',';
        first=false;
        auto site=graph.call(counts[id].firstSite);
        out << R"({"lemma":)";
        write_node(out,graph,id);
        out << R"(,"user":)";
        write_node(out,graph,site.source);
        out << R"(,"line":)" << site.line << R"(,"column":)" << site.column;
        write_global_counts(out,global[id]);
        out << '}';
    }
    out << "]}";
}

// Parallel links retain their individual coordinates. Unknown targets keep
// the recorded name and reason and never become synthetic graph vertices.
void write_sites(std::ostream& out,const Snapshot& graph,const std::vector<Id>& sites) {
    out << '[';
    bool first=true;
    for (Id id:sites) {
        if (!first) out << ',';
        first=false;
        auto site=graph.call(id);
        out << R"({"source":)" << quote(graph.key(site.source))
            << R"(,"line":)" << site.line << R"(,"column":)" << site.column;
        if (site.target!=unknown) out << R"(,"target":)" << quote(graph.key(site.target));
        else out << R"(,"name":)" << quote(graph.text(site.name))
                 << R"(,"reason":)" << quote(graph.text(site.reason));
        out << '}';
    }
    out << ']';
}

// An incomplete traversal may still prove a cycle. It cannot establish
// absence of cycles or exact local incoming counts.
void write_selection(std::ostream& out,const Snapshot& graph,const Selection& result,
                     const std::vector<Incoming>& global,const std::vector<Incoming>& counts,Id root) {
    bool targeted=root!=unknown;
    bool truncated=result.unresolvedSites>result.unresolved.size();
    if (targeted && (result.nodeCount>result.nodes.size() || result.usesSites>result.links.size()))
        truncated=true;
    out << R"(,"nodeCount":)" << result.nodeCount << R"(,"usesSites":)" << result.usesSites
        << R"(,"selfSites":)" << result.selfSites << R"(,"unresolvedSites":)" << result.unresolvedSites
        << R"(,"probes":)" << result.probes << R"(,"complete":)" << (result.complete?"true":"false")
        << R"(,"hasCycle":)";
    if (result.hasCycle) out << "true";
    else if (targeted && result.complete) out << "false";
    else out << "null";
    out << R"(,"detailsTruncated":)" << (truncated?"true":"false") << R"(,"nodes":[)";
    bool first=true;
    for (Id id:result.nodes) {
        if (!first) out << ',';
        first=false;
        write_node(out,graph,id,&global[id],result.complete?&counts[id]:nullptr);
    }
    out << R"(],"links":)";
    write_sites(out,graph,result.links);
    out << R"(,"unresolved":)";
    write_sites(out,graph,result.unresolved);
}
}

// A complete closure is minimal for the resolved uses relation in this
// snapshot. Neither lexical extraction nor this traversal validates proofs.
void proof_slice(const Snapshot& graph,Text target,size_t limit,size_t budget,std::ostream& out) {
    Id root=select_root(graph,target);
    Selection result;
    auto index=scan(graph,root!=unknown,result,budget,limit);
    std::vector<Incoming> local;
    if (root!=unknown) {
        auto color=traverse(index,root,result,budget,limit);
        if (result.complete) local=count_local(index,color);
    }
    const auto& counts=root==unknown?index.incoming:local;
    SingleUse singles;
    if (result.complete) singles=classify(graph,counts,root,limit);
    out << R"({"relation":"uses","interpretation":"recorded-dependencies-only","scope":)"
        << (root==unknown?R"("snapshot")":R"("slice")") << R"(,"target":)";
    if (root==unknown) out << "null";
    else write_node(out,graph,root);
    out << R"(,"budget":)" << budget;
    write_selection(out,graph,result,index.incoming,counts,root);
    out << R"(,"singleUse":)";
    if (result.complete) write_singles(out,graph,singles,counts,index.incoming);
    else out << "null";
    out << "}\n";
}
}
