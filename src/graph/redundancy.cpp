#include "redundancy.hpp"
#include <algorithm>
#include <ostream>
#include <span>

namespace ct {
namespace {
using Row=std::span<const Id>;

// Compact sorted rows avoid random decompression of the same popular targets.
// The offsets include one final sentinel, also for an empty graph.
struct Uses {
    std::vector<Id> offsets{0},targets;
    size_t sites=0,self=0,unresolved=0;

    // Borrow the complete set of distinct non-self destinations for source.
    Row row(Id source) const {
        return Row(targets).subspan(offsets[source],offsets[source+1]-offsets[source]);
    }

    // Sort only the new row. Count all repeated non-self sites past the first
    // implicitly as sites - self - targets.size() in the final report.
    void finish_row() {
        auto first=targets.begin()+offsets.back();
        std::sort(first,targets.end());
        targets.erase(std::unique(first,targets.end()),targets.end());
        offsets.push_back(Id(targets.size()));
    }
};

// Scan graph once in caller order. Every target later used as an array index
// must be valid even when the operator did not run the separate verify command.
Uses project(const Snapshot& graph) {
    Uses uses;
    size_t next=0;
    for (Id source=0;source<graph.size();++source) {
        auto node=graph.node(source);
        if (node.first!=next || node.count>graph.sites()-next)
            throw std::runtime_error("invalid redundancy site range");
        size_t end=next+node.count;
        for (;next<end;++next) {
            auto call=graph.call(next);
            if (call.source!=source || (call.target!=unknown && call.target>=graph.size()))
                throw std::runtime_error("invalid redundancy endpoint");
            if (call.target==unknown) {
                ++uses.unresolved;
                continue;
            }
            if (graph.text(call.reason)!="uses") continue;
            ++uses.sites;
            if (call.target==source) ++uses.self;
            else uses.targets.push_back(call.target);
        }
        uses.finish_row();
    }
    if (next!=graph.sites() || next-uses.unresolved!=graph.edges())
        throw std::runtime_error("invalid redundancy site totals");
    return uses;
}

struct Witness { Id source,via,target; };
struct TwoHop {
    size_t edges=0,probes=0;
    bool complete=true;
    std::vector<Witness> examples;
};

// For each source A mark its direct targets, then inspect B→C for each A→B.
// Clearing C after its first hit counts A→C once even across multiple paths.
// No self edges survived projection, so A, B and C must be distinct.
// Only this stage spends request.budget. A partial result retains proven hits.
TwoHop two_hop(const Uses& uses,RedundancyRequest request) {
    TwoHop result;
    std::vector<uint8_t> pending(uses.offsets.size()-1);
    for (Id source=0;source<pending.size();++source) {
        auto direct=uses.row(source);
        if (direct.size()<2) continue;
        for (Id target:direct) pending[target]=1;
        for (Id via:direct) {
            for (Id target:uses.row(via)) {
                if (result.probes==request.budget) {
                    result.complete=false;
                    return result;
                }
                ++result.probes;
                if (!pending[target]) continue;
                pending[target]=0;
                ++result.edges;
                if (result.examples.size()<request.limit)
                    result.examples.push_back({source,via,target});
            }
        }
        for (Id target:direct) pending[target]=0;
    }
    return result;
}

constexpr size_t minTargets=2;
constexpr size_t shownTargets=16;
struct Group { Id first,second; size_t count; };
struct Repeated {
    size_t groups=0,sources=0;
    std::vector<Group> examples;
};

// Order eligible sources by decreasing degree, exact target row, then source ID.
// Large sets appear first. Comparing whole rows avoids hash collisions and
// grouping equal-sized sets that only share some targets.
Repeated repeated_sets(const Uses& uses,size_t limit) {
    std::vector<Id> sources;
    for (Id id=0;id+1<uses.offsets.size();++id)
        if (uses.row(id).size()>=minTargets) sources.push_back(id);
    std::sort(sources.begin(),sources.end(),[&](Id a,Id b) {
        auto left=uses.row(a),right=uses.row(b);
        if (left.size()!=right.size()) return left.size()>right.size();
        auto order=std::lexicographical_compare_three_way(left.begin(),left.end(),right.begin(),right.end());
        return order==0 ? a<b : order<0;
    });
    Repeated result;
    size_t begin=0;
    while (begin<sources.size()) {
        size_t end=begin+1;
        auto row=uses.row(sources[begin]);
        while (end<sources.size() && std::ranges::equal(row,uses.row(sources[end]))) ++end;
        if (end-begin>=2) {
            ++result.groups;
            result.sources+=end-begin;
            if (result.examples.size()<limit)
                result.examples.push_back({sources[begin],sources[begin+1],end-begin});
        }
        begin=end;
    }
    return result;
}

// Use the same declaration key as export. Identical names at different
// coordinates represent distinct nodes in graph.
void write_node(std::ostream& out,const Snapshot& graph,Id id) {
    out << R"({"id":)" << quote(graph.key(id))
        << R"(,"name":)" << quote(graph.text(graph.node(id).name)) << '}';
}

// Report the inspection bound separately from the witness sample in result.
void write_two_hop(std::ostream& out,const Snapshot& graph,const TwoHop& result,size_t budget) {
    out << R"({"edges":)" << result.edges << R"(,"complete":)" << (result.complete?"true":"false")
        << R"(,"budget":)" << budget << R"(,"probes":)" << result.probes
        << R"(,"examplesTruncated":)" << (result.edges>result.examples.size()?"true":"false")
        << R"(,"examples":[)";
    bool first=true;
    for (auto hit:result.examples) {
        if (!first) out << ',';
        first=false;
        out << R"({"source":)";
        write_node(out,graph,hit.source);
        out << R"(,"via":)";
        write_node(out,graph,hit.via);
        out << R"(,"target":)";
        write_node(out,graph,hit.target);
        out << '}';
    }
    out << "]}";
}

// Each group shows two source witnesses and a bounded preview of their shared
// targets. Both counts reflect the complete rows in uses at this snapshot.
void write_repeated(std::ostream& out,const Snapshot& graph,const Uses& uses,const Repeated& result) {
    out << R"({"groups":)" << result.groups << R"(,"sources":)" << result.sources
        << R"(,"minTargets":)" << minTargets
        << R"(,"examplesTruncated":)" << (result.groups>result.examples.size()?"true":"false")
        << R"(,"examples":[)";
    bool first=true;
    for (auto group:result.examples) {
        if (!first) out << ',';
        first=false;
        auto targets=uses.row(group.first);
        out << R"({"sourceCount":)" << group.count << R"(,"sources":[)";
        write_node(out,graph,group.first);
        out << ',';
        write_node(out,graph,group.second);
        out << R"(],"targetCount":)" << targets.size()
            << R"(,"targetsTruncated":)" << (targets.size()>shownTargets?"true":"false")
            << R"(,"targets":[)";
        for (size_t i=0;i<std::min(shownTargets,targets.size());++i) {
            if (i) out << ',';
            write_node(out,graph,targets[i]);
        }
        out << "]}";
    }
    out << "]}";
}
}

// Count structural candidates without inferring equivalence or removability.
// request.limit affects examples only. All metrics refer to the input graph.
void redundancy(const Snapshot& graph,RedundancyRequest request,std::ostream& out) {
    auto uses=project(graph);
    auto hits=two_hop(uses,request);
    auto repeated=repeated_sets(uses,request.limit);
    out << R"({"relation":"uses","interpretation":"structural-candidates-only","nodes":)" << graph.size()
        << R"(,"edges":)" << graph.edges() << R"(,"unresolvedSites":)" << uses.unresolved
        << R"(,"usesSites":)" << uses.sites << R"(,"selfSites":)" << uses.self
        << R"(,"duplicateSites":)" << uses.sites-uses.self-uses.targets.size()
        << R"(,"uniqueEdges":)" << uses.targets.size() << R"(,"twoHop":)";
    write_two_hop(out,graph,hits,request.budget);
    out << R"(,"repeatedSets":)";
    write_repeated(out,graph,uses,repeated);
    out << "}\n";
}
}
