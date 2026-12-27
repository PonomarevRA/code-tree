// Compare semantic snapshots of the same ordered sources. Do not silently compare
// numeric targets when a change to the declaration inventory has shifted their IDs.
#include "snapshot.hpp"
#include <algorithm>
#include <fstream>
#include <iostream>
#include <tuple>
#include <vector>

namespace {
using namespace ct;
using EdgeKey = std::tuple<Id,Id,Id>;

// Read one sorted multiset of resolved occurrences, not just aggregate counts.
void uses(const Snapshot& graph, Vertex node, std::vector<EdgeKey>& out,
          std::ostream* imports=nullptr) {
    out.clear();
    for (Id j=0; j<node.count; ++j) {
        auto edge=graph.call(node.first+j);
        if (edge.target==unknown) continue;
        auto kind=graph.text(edge.reason);
        if (kind=="uses") out.emplace_back(edge.line,edge.column,edge.target);
        if (imports && kind=="includes" && graph.text(node.kind)=="lean-import")
            *imports << graph.text(node.file) << '\t' << graph.text(graph.node(edge.target).file) << '\n';
    }
    std::sort(out.begin(),out.end());
}

// Fail closed if a target could refer to different declarations in the two runs.
void same_declaration(const Snapshot& a, const Snapshot& b, Vertex x, Vertex y) {
    if (x.line!=y.line || x.column!=y.column || a.text(x.file)!=b.text(y.file) ||
        a.text(x.kind)!=b.text(y.kind) || a.text(x.name)!=b.text(y.name))
        throw std::runtime_error("declaration order or identity changed");
}

// Emit source and target coordinates for manual checks of both gains and losses.
void delta(std::ostream& stream, const Snapshot& graph, Vertex source,
           EdgeKey key) {
    auto [line,column,id]=key;
    auto target=graph.node(id);
    stream << graph.text(source.file) << '\t' << line << '\t' << column << '\t'
           << graph.text(source.name) << '\t' << graph.text(target.file) << '\t'
           << target.line << '\t' << target.column << '\t' << graph.text(target.name) << '\n';
}

// Merge only one pair of outgoing rows at a time, even on multi-million-node inputs.
void compare(const Snapshot& a, const Snapshot& b, const std::string& prefix) {
    if (a.size()!=b.size()) throw std::runtime_error("declaration count changed");
    std::ofstream added(prefix+".added"), lost(prefix+".lost"), imports(prefix+".includes");
    std::vector<EdgeKey> left,right;
    size_t gained=0,removed=0,retained=0;
    for (Id id=0; id<a.size(); ++id) {
        auto x=a.node(id), y=b.node(id);
        same_declaration(a,b,x,y);
        uses(a,x,left);
        uses(b,y,right,&imports);
        auto i=left.begin(), j=right.begin();
        while (i!=left.end() || j!=right.end()) {
            if (j==right.end() || (i!=left.end() && *i<*j)) {
                delta(lost,a,x,*i++);
                ++removed;
            } else if (i==left.end() || *j<*i) {
                delta(added,b,y,*j++);
                ++gained;
            } else {
                ++i; ++j; ++retained;
            }
        }
    }
    if (!added.flush() || !lost.flush() || !imports.flush())
        throw std::runtime_error("cannot write comparison");
    std::cout << "{\"added\":" << gained << ",\"lost\":" << removed
              << ",\"retained\":" << retained << "}\n";
}
}

// Inputs are verified, immutable graph folders constructed by the replay script.
int main(int argc,char** argv) {
    if (argc!=4) return 2;
    try {
        compare(ct::Snapshot(argv[1]),ct::Snapshot(argv[2]),argv[3]);
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
