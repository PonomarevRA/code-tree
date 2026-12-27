// Publish a directed multigraph independent of source-language binding rules.
#include "snapshot.hpp"

// argv[1] names a new snapshot. Self and cyclic uses need explicit coverage
// because a source provider can reject them before the graph is written.
int main(int argc,char** argv) {
    if (argc!=2) return 2;
    ct::Graph graph;
    // Deliberate homonyms ensure comparisons use node identity.
    for (ct::Id i=0;i<8;++i)
        graph.nodes.push_back({"graph",i+1,1,"same","node","","fixture"});
    auto link=[&](ct::Id source,ct::Id target,const char* reason="uses") {
        auto column=ct::Id(graph.edges.size()+2);
        graph.edges.push_back({source,target,{source+1,column,"same",reason}});
    };
    link(0,0);
    link(0,0);
    link(0,1);
    link(1,0);
    link(1,1);
    link(1,2,"contains");
    link(2,0);
    link(2,1);
    link(2,0);
    link(3,1);
    link(3,0);
    link(4,0);
    link(4,1);
    link(5,0);
    link(5,2);
    link(6,2);
    link(6,0);
    link(7,0);
    link(7,3);
    graph.nodes[2].unresolved.push_back({3,25,"lost","missing"});
    ct::publish(argv[1],graph,"{}");
    ct::Snapshot(argv[1]).verify();
}
