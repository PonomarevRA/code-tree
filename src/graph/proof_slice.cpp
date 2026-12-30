#include "proof_slice.hpp"
#include <ostream>
#include <unordered_map>

namespace ct {
namespace {

struct Match {
    Id id=unknown;
    bool ambiguous=false;

    // Multiple declarations require an explicit coordinate even when the
    // corresponding name occurs just once in the request.
    void add(Id candidate) {
        if (id!=unknown) ambiguous=true;
        id=candidate;
    }

    Id resolve() const {
        if (ambiguous) throw std::invalid_argument("ambiguous proof target, use file:line:column");
        if (id==unknown) throw std::invalid_argument("unknown proof target");
        return id;
    }
};

using RequestedNames=std::unordered_map<Text,Match>;

// Preserve the public file:line:column key even when paths contain colons.
// Exact names can be used without a separate symbol index on graph-only inputs.
Id select_root(const Snapshot& graph,Text target) {
    if (target.empty()) return unknown;
    if (target.find(':')!=Text::npos) return graph.find(target);
    Match found;
    for (Id id=0;id<graph.size();++id) {
        if (graph.text(graph.node(id).name)==target) found.add(id);
        if (found.ambiguous) break;
    }
    return found.resolve();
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
Index scan(const Snapshot& graph,bool targeted,Selection& result,size_t budget,size_t limit,
           RequestedNames* names=nullptr) {
    Index index;
    index.incoming.resize(graph.size());
    if (targeted) {
        index.offsets.reserve(size_t(graph.size())+1);
        index.targets.reserve(graph.sites());
    } else result.nodeCount=graph.size();

    Id site=0,unresolved=0;
    for (Id source=0;source<graph.size();++source) {
        auto node=graph.node(source);
        if (names) {
            auto found=names->find(graph.text(node.name));
            if (found!=names->end()) found->second.add(source);
        }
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

struct Frame { Id source,next; };

// Global counts use snapshot IDs directly. Local counts occupy only the
// visited rows, addressed through their slot in the current traversal.
struct Counts {
    const std::vector<Incoming>& rows;
    std::span<const Id> slots={};

    const Incoming& operator[](Id id) const {
        return rows[slots.empty()?id:slots[id]];
    }
};

struct Traversal {
    std::vector<Id> slots,visited;
    std::vector<Incoming> incoming;
    std::vector<Frame> stack;

    explicit Traversal(Id size):slots(size,unknown) {}

    // Partial traversals also leave active nodes. Reset them together with
    // finished nodes, without touching the rest of the snapshot.
    void reset() {
        for (Id id:visited) slots[id]=unknown;
        visited.clear();
        stack.clear();
        incoming.clear();
    }
};

// An edge to an active ancestor closes a cycle. An edge to a finished node
// can share a dependency across branches without making a cycle.
void traverse(const Index& index,Id root,Selection& result,size_t budget,size_t limit,Traversal& work) {
    work.reset();
    auto& stack=work.stack;
    // A slot below active marks a finished vertex. The exact slot is only
    // assigned once all reachable rows have been collected.
    const Id active=index.incoming.size();
    auto enter=[&](Id source) {
        work.slots[source]=active;
        work.visited.push_back(source);
        stack.push_back({source,index.offsets[source]});
        ++result.nodeCount;
        if (result.nodes.size()<limit) result.nodes.push_back(source);
    };
    enter(root);
    while (!stack.empty()) {
        Id source=stack.back().source;
        if (stack.back().next==index.offsets[source+1]) {
            work.slots[source]=0;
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
        if (target==index.incoming.size()) continue;
        result.observe(source,target,site,limit,true);
        if (target==unknown) continue;
        if (work.slots[target]==active) result.hasCycle=true;
        if (work.slots[target]==unknown) enter(target);
    }
}

// A complete closure contains every resolved uses target of its rows.
// Replay uninterrupted rows to count distinct users. Snapshot order also
// preserves the original example selection when the limit truncates it.
void count_local(const Index& index,Traversal& work) {
    std::sort(work.visited.begin(),work.visited.end());
    work.incoming.resize(work.visited.size());
    for (Id slot=0;slot<work.visited.size();++slot) work.slots[work.visited[slot]]=slot;
    for (Id source:work.visited) {
        for (Id site=index.offsets[source];site<index.offsets[source+1];++site) {
            Id target=index.targets[site];
            if (target<work.slots.size()) work.incoming[work.slots[target]].add(source,site);
        }
    }
}

struct SingleUse {
    size_t oneSite=0,oneUser=0;
    std::vector<Id> examples;
};

// Lean normalizes both lemma and theorem to lean-theorem. A sole self-use
// has no external consumer. A selected root is never its own intermediate.
SingleUse classify(const Snapshot& graph,Counts counts,Id root,size_t limit,
                   std::span<const Id> visited={}) {
    SingleUse result;
    for (Id slot=0;slot<counts.rows.size();++slot) {
        Id id=root==unknown ? slot : visited[slot];
        const auto& count=counts.rows[slot];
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
                   Counts counts,const std::vector<Incoming>& global) {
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
                     const std::vector<Incoming>& global,Counts counts,Id root) {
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

// Both single and batched queries emit exactly the same JSON line.
void write_report(std::ostream& out,const Snapshot& graph,const Index& index,Id root,size_t budget,
                  const Selection& result,Counts counts,const SingleUse& singles) {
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

// Keep per-root limits and counts separate from the shared snapshot index.
void slice(const Snapshot& graph,const Index& index,Id root,Traversal& work,
           size_t limit,size_t budget,std::ostream& out) {
    Selection result;
    traverse(index,root,result,budget,limit,work);
    SingleUse singles;
    if (result.complete) {
        count_local(index,work);
        singles=classify(graph,{work.incoming,work.slots},root,limit,work.visited);
    }
    write_report(out,graph,index,root,budget,result,{work.incoming,work.slots},singles);
}
}

// A complete closure is minimal for the resolved uses relation in this
// snapshot. Neither lexical extraction nor this traversal validates proofs.
void proof_slice(const Snapshot& graph,Text target,size_t limit,size_t budget,std::ostream& out) {
    Id root=select_root(graph,target);
    Selection result;
    auto index=scan(graph,root!=unknown,result,budget,limit);
    if (root!=unknown) {
        Traversal work(graph.size());
        return slice(graph,index,root,work,limit,budget,out);
    }
    SingleUse singles;
    if (result.complete) singles=classify(graph,{index.incoming},root,limit);
    write_report(out,graph,index,root,budget,result,{index.incoming},singles);
}

// Resolve requested names during the one validation pass. Coordinate-only
// batches skip name decoding and use the snapshot's existing location index.
void proof_slices(const Snapshot& graph,std::span<const std::string> targets,
                  size_t limit,size_t budget,std::ostream& out) {
    RequestedNames names;
    for (Text target:targets)
        if (target.find(':')==Text::npos) names.try_emplace(target);
    Selection unused;
    auto index=scan(graph,true,unused,budget,limit,names.empty()?nullptr:&names);
    Traversal work(graph.size());
    size_t line=0;
    for (Text target:targets) {
        ++line;
        Id root;
        try {
            if (target.empty()) throw std::invalid_argument("missing proof target");
            root=target.find(':')==Text::npos ? names.at(target).resolve() : graph.find(target);
        } catch (const std::invalid_argument& error) {
            throw std::invalid_argument("proof batch line "+std::to_string(line)+": "+error.what());
        }
        slice(graph,index,root,work,limit,budget,out);
        out.flush();
        if (!out) throw std::runtime_error("cannot write proof batch");
    }
}
}
