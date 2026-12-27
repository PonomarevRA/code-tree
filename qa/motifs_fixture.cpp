// Feed exact directed uses graphs to the CLI tests, including cyclic
// dependencies that a language's source resolver may decline to emit.
#include "snapshot.hpp"
#include <iostream>

// Read a vertex count and pairs of zero-based theorem IDs from stdin.
// Exported line numbers distinguish the deliberately homonymous nodes.
int main(int argc,char** argv) {
    ct::Id count;
    if (argc!=2 || !(std::cin>>count)) return 2;
    ct::Graph graph;
    for (ct::Id i=0;i<count;++i)
        graph.nodes.push_back({"proof",i+1,1,"same","lean-theorem","","fixture"});
    ct::Id source,target;
    while (std::cin>>source) {
        if (!(std::cin>>target) || source>=count || target>=count) return 2;
        auto column=ct::Id(graph.edges.size()+2);
        graph.edges.push_back({source,target,{source+1,column,"same","uses"}});
    }
    ct::publish(argv[1],graph,"{}");
    ct::Snapshot(argv[1]).verify();
}
