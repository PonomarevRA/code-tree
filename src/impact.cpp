#include "impact.hpp"
#include "query.hpp"
#include <ostream>
#include <unordered_set>

namespace ct {
namespace {
// The location index is ordered by (file,line,column) in all graph encodings.
Id first_location(const Snapshot& graph,Text path) {
    Id low=0,high=graph.size();
    while (low<high) {
        Id mid=low+(high-low)/2;
        auto node=graph.node(graph.location(mid));
        if (graph.text(node.file)<path) low=mid+1;
        else high=mid;
    }
    return low;
}

struct Hit {
    Id id,depth,via;
    bool test=false;
};

struct Traversal {
    const Snapshot& graph;
    std::unordered_set<Id> seen;
    std::vector<Hit> queue;
    std::vector<Text> missing;
    size_t visited=0;

    explicit Traversal(const Snapshot& snapshot):graph(snapshot) {}

    // First discovery in a multi-source breadth-first walk is shortest.
    void visit(Id id,Id depth=0,Id via=unknown) {
        if (seen.insert(id).second) queue.push_back({id,depth,via});
    }

    // A path may occur only in the other revision or have no declarations.
    void seed(const ImpactRequest& request) {
        if (request.files.empty()==request.nodes.empty())
            throw std::invalid_argument("supply either --file or --node roots");
        for (Text key:request.nodes) visit(graph.find(key));
        std::unordered_set<Text> files;
        for (Text path:request.files) {
            check_utf8(path);
            if (!files.insert(path).second) continue;
            Id begin=first_location(graph,path),i=begin;
            while (i<graph.size()) {
                Id id=graph.location(i);
                if (graph.text(graph.node(id).file)!=path) break;
                visit(id);
                ++i;
            }
            if (i==begin) missing.push_back(path);
        }
    }

    // A test annotation labels its target. Following it would promote the
    // enclosing module to a caller and implicate unrelated importers.
    bool walk(size_t budget) {
        for (size_t i=0;i<queue.size();++i) {
            auto node=graph.node(queue[i].id);
            for (size_t j=0;j<node.incoming;++j) {
                if (visited==budget) return false;
                ++visited;
                Id slot=graph.incoming(node.reverse+j);
                auto edge=graph.call(slot);
                if (edge.target!=queue[i].id || edge.source>=graph.size())
                    throw std::runtime_error("invalid reverse impact edge");
                auto reason=graph.text(edge.reason);
                if (reason=="test_case") queue[i].test=true;
                else if (reason!="test_fixture" && reason!="test_hook")
                    visit(edge.source,queue[i].depth+1,slot);
            }
        }
        return true;
    }
};

// One link per non-root suffices to reconstruct a shortest explanation.
void write_hit(std::ostream& out,const Snapshot& graph,Hit hit) {
    auto node=graph.node(hit.id);
    auto key=quote(graph.key(hit.id));
    out << R"({"id":)" << key << R"(,"file":)" << quote(graph.text(node.file))
        << R"(,"name":)" << quote(graph.text(node.name))
        << R"(,"kind":)" << quote(graph.text(node.kind))
        << R"(,"depth":)" << hit.depth << R"(,"test":)" << (hit.test?"true":"false")
        << R"(,"via":)";
    if (hit.via==unknown) out << "null";
    else {
        auto edge=graph.call(hit.via);
        out << R"({"source":)" << key << R"(,"target":)" << quote(graph.key(edge.target))
            << R"(,"relation":)" << quote(edge_relation(graph.text(edge.reason))) << '}';
    }
    out << '}';
}
}

// A partial report never claims that its test list is exhaustive.
void impact(const Snapshot& graph,const ImpactRequest& request,std::ostream& out) {
    Traversal result(graph);
    result.seed(request);
    bool complete=result.walk(request.budget);
    out << R"({"status":)" << (complete?R"("complete")":R"("budget-exhausted")")
        << R"(,"visitedEdges":)" << result.visited << R"(,"missing":[)";
    for (size_t i=0;i<result.missing.size();++i) {
        if (i) out << ',';
        out << quote(result.missing[i]);
    }
    out << R"(],"rows":[)";
    for (size_t i=0;i<result.queue.size();++i) {
        if (i) out << ',';
        write_hit(out,graph,result.queue[i]);
    }
    out << R"(],"tests":[)";
    bool first=true;
    for (auto hit:result.queue) {
        if (!hit.test) continue;
        if (!first) out << ',';
        first=false;
        out << quote(graph.key(hit.id));
    }
    out << "]}\n";
}
}
