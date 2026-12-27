#include "motifs_shape.hpp"
#include <map>
#include <ostream>

namespace ct::motif {
namespace {
using namespace shape;
constexpr size_t maxExamples=10000,maxShapeKeys=393216,maxKeyBytes=128u<<20;

// Normalize declaration kinds by content even for separate string pool entries.
// Keep every resolved non-self uses pair once, in a compact forward index.
Uses project(const Snapshot& graph) {
    Uses uses;
    std::map<Text,Id> kinds{{"lean-theorem",theorem},{"lean-axiom",axiom}};
    uses.offsets.reserve(size_t(graph.size())+1);
    uses.kinds.reserve(graph.size());
    uses.targets.reserve(graph.edges());
    size_t next=0;
    for (Id id=0;id<graph.size();++id) {
        auto node=graph.node(id);
        if (node.first!=next || node.count>graph.sites()-next)
            throw std::runtime_error("invalid motifs site range");
        auto kind=kinds.try_emplace(graph.text(node.kind),Id(kinds.size())).first;
        uses.kinds.push_back(kind->second);
        size_t end=next+node.count;
        for (;next<end;++next) {
            auto call=graph.call(next);
            if (call.source!=id || (call.target!=unknown && call.target>=graph.size()))
                throw std::runtime_error("invalid motifs endpoint");
            if (call.target==unknown) {
                ++uses.unresolved;
                continue;
            }
            if (graph.text(call.reason)!="uses") continue;
            ++uses.sites;
            if (call.target==id) ++uses.self;
            else uses.targets.push_back(call.target);
        }
        auto first=uses.targets.begin()+uses.offsets.back();
        std::sort(first,uses.targets.end());
        uses.targets.erase(std::unique(first,uses.targets.end()),uses.targets.end());
        uses.offsets.push_back(Id(uses.targets.size()));
    }
    if (next!=graph.sites() || next-uses.unresolved!=graph.edges())
        throw std::runtime_error("invalid motifs site totals");
    return uses;
}

struct Witness {
    Id root=unknown;
    std::vector<uint8_t> order;
};

struct ShapeGroup {
    size_t count=0,nodes=0,edges=0,radius=0;
    Witness first,second;
    auto rank() const { return std::tuple(nodes,edges,count,unknown-first.root); }
    bool operator>(const ShapeGroup& other) const { return rank()>other.rank(); }
};

struct Shapes : Results<ShapeGroup> {
    size_t scanned=0,eligible=0,oversized=0,orderLimited=0;
    bool keyLimitReached=false;
};

struct ShapeIndex {
    std::map<Key,ShapeGroup> groups;
    size_t keyBytes=0;

    // Enforce deep memory limits only for a new key. Repeated shapes
    // increase their counts but retain at most two witnesses.
    bool insert(const Neighborhood& n,Key key,const Order& order,size_t depth) {
        size_t bytes=key.size()*sizeof(uint64_t);
        bool full=groups.size()==maxShapeKeys || keyBytes+bytes>maxKeyBytes;
        if (depth>2 && full && !groups.contains(key)) return false;
        auto& group=groups[std::move(key)];
        if (!group.count) {
            keyBytes+=bytes;
            group.first={n.ids[0],{order.begin(),order.begin()+n.size}};
            group.nodes=n.size;
            group.edges=n.edges;
            group.radius=n.distance[n.size-1];
        } else if (group.count==1) group.second={n.ids[0],{order.begin(),order.begin()+n.size}};
        ++group.count;
        return true;
    }
};

// Scan one bounded neighborhood per root, dropping unfinished keys. Only
// budget or index exhaustion stops the search for later, cheaper roots.
Shapes find_shapes(const Uses& uses,size_t limit,size_t depth,Budget& budget,
                   std::span<uint8_t> slots) {
    Shapes result;
    ShapeIndex index;
    for (Id id=0;id<uses.kinds.size();++id) {
        Neighborhood n;
        auto status=n.collect(uses,id,depth,budget,slots);
        if (status==Neighborhood::exhausted) break;
        if (status==Neighborhood::oversized) {
            ++result.oversized;
            ++result.scanned;
            continue;
        }
        if (n.size<3) {
            ++result.scanned;
            continue;
        }
        Canonical search{uses,n,budget,depth>2};
        auto outcome=search.run();
        if (outcome==Canonical::exhausted) break;
        if (outcome==Canonical::limited) {
            ++result.orderLimited;
            ++result.scanned;
            continue;
        }
        if (!index.insert(n,std::move(search.best),search.order,depth)) {
            result.keyLimitReached=true;
            break;
        }
        ++result.eligible;
        ++result.scanned;
    }
    result.complete=result.scanned==uses.kinds.size() && !result.orderLimited;
    for (auto& [key,group]:index.groups)
        if (group.count>=2) result.add(group,limit);
    return result;
}
}

// Emit the same identifier as export, with explicit source coordinates.
void write_node(std::ostream& out,const Snapshot& graph,Id id) {
    auto node=graph.node(id);
    out << R"({"id":)" << quote(graph.key(id))
        << R"(,"name":)" << quote(graph.text(node.name))
        << R"(,"kind":)" << quote(graph.text(node.kind))
        << R"(,"file":)" << quote(graph.text(node.file))
        << R"(,"line":)" << node.line << '}';
}

namespace {
// Reconstruct only retained examples. Canonical order aligns the two node
// arrays, so each edge has exactly the same local indices in both witnesses.
void write_shape(std::ostream& out,const Snapshot& graph,const Uses& uses,const Witness& witness,
                 size_t depth,std::span<uint8_t> slots) {
    Neighborhood n;
    Budget replay{maxNodes*maxNodes};
    if (n.collect(uses,witness.root,depth,replay,slots)!=Neighborhood::ready)
        throw std::runtime_error("inconsistent motif witness");
    const auto& indices=witness.order;
    out << R"({"nodes":[)";
    for (size_t i=0;i<n.size;++i) {
        if (i) out << ',';
        write_node(out,graph,n.ids[indices[i]]);
    }
    out << R"(],"edges":[)";
    for (size_t i=1;i<=n.degree;++i) {
        if (i>1) out << ',';
        out << "[0," << i << ']';
    }
    for (size_t i=1;i<n.size;++i) {
        if (!n.outdegree[indices[i]]) continue;
        auto bit=uint64_t{1}<<(indices[i]-1);
        for (size_t j=0;j<n.size;++j)
            if (n.parents[indices[j]]&bit) out << ",[" << i << ',' << j << ']';
    }
    out << "]}";
}

// Distinguish omitted or unvisited roots from display-only truncation.
void write_shapes(std::ostream& out,const Snapshot& graph,const Uses& uses,Shapes& shapes,
                  size_t depth,std::span<uint8_t> slots) {
    out << R"({"groups":)" << shapes.groups << R"(,"sources":)" << shapes.occurrences
        << R"(,"maxFanout":)" << maxFanout << R"(,"maxNodes":)" << maxNodes
        << R"(,"scannedRoots":)" << shapes.scanned << R"(,"eligibleRoots":)" << shapes.eligible
        << R"(,"oversizedRoots":)" << shapes.oversized
        << R"(,"smallRoots":)" << shapes.scanned-shapes.eligible-shapes.oversized-shapes.orderLimited;
    if (depth>2)
        out << R"(,"maxOrders":)" << maxOrders << R"(,"orderLimitedRoots":)" << shapes.orderLimited
            << R"(,"maxShapeKeys":)" << maxShapeKeys << R"(,"maxKeyBytes":)" << maxKeyBytes
            << R"(,"keyLimitReached":)" << (shapes.keyLimitReached?"true":"false");
    out << R"(,"complete":)" << (shapes.complete?"true":"false")
        << R"(,"examplesTruncated":)" << (shapes.groups>shapes.examples.size()?"true":"false")
        << R"(,"examples":[)";
    std::sort(shapes.examples.begin(),shapes.examples.end(),Shapes::better);
    bool first=true;
    for (auto& group:shapes.examples) {
        if (!first) out << ',';
        first=false;
        out << R"({"sourceCount":)" << group.count << R"(,"nodeCount":)" << group.nodes
            << R"(,"edgeCount":)" << group.edges;
        if (depth>2) out << R"(,"radius":)" << group.radius;
        out << R"(,"examples":[)";
        write_shape(out,graph,uses,group.first,depth,slots);
        out << ',';
        write_shape(out,graph,uses,group.second,depth,slots);
        out << "]}";
    }
    out << "]}";
}

}
}

namespace ct {
// Share the budget between shapes and paths, in that order. Reading the
// snapshot, constructing the indexes and rendering examples use no probes.
void motifs(const Snapshot& graph,size_t limit,size_t budget,std::ostream& out,size_t depth) {
    using namespace motif;
    if (!limit || limit>maxExamples || !budget || depth<2 || depth>maxMotifDepth)
        throw std::invalid_argument("invalid motifs bounds");
    auto uses=project(graph);
    Budget work{budget};
    std::vector<uint8_t> slots(uses.kinds.size());
    auto shapes=find_shapes(uses,limit,depth,work,slots);
    auto shapeProbes=work.probes;
    auto chains=find_chains(uses,limit,depth,work);
    out << R"({"relation":"uses","interpretation":"structural-candidates-only","depth":)" << depth << R"(,"nodes":)"
        << graph.size() << R"(,"edges":)" << graph.edges() << R"(,"unresolvedSites":)" << uses.unresolved
        << R"(,"usesSites":)" << uses.sites << R"(,"selfSites":)" << uses.self
        << R"(,"duplicateSites":)" << uses.sites-uses.self-uses.targets.size()
        << R"(,"uniqueEdges":)" << uses.targets.size() << R"(,"budget":)" << budget
        << R"(,"probes":)" << work.probes << R"(,"subgraphProbes":)" << shapeProbes
        << R"(,"chainProbes":)" << work.probes-shapeProbes
        << R"(,"complete":)" << (shapes.complete && chains.complete?"true":"false")
        << R"(,"similarSubgraphs":)";
    write_shapes(out,graph,uses,shapes,depth,slots);
    out << R"(,"proofChains":)";
    write_chains(out,graph,uses,chains,depth);
    out << "}\n";
}
}
