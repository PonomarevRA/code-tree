// Emit physical call identities without materializing a multi-million-edge JSON export.
#include "snapshot.hpp"
#include <iostream>
#include <unordered_set>

int main(int argc,char** argv) {
    if (argc!=2) return 2;
    ct::Snapshot graph(argv[1]);
    graph.verify();
    const std::unordered_set<ct::Text> other{"reads","writes","uses","inherits","implements","reads_field",
        "writes_field","dispatches_to","includes","imports","contains","depends_on","links"};
    std::ios::sync_with_stdio(false);
    for (ct::Id i=0;i<graph.sites();++i) {
        auto call=graph.call(i);
        if (call.target==ct::unknown || other.contains(graph.text(call.reason))) continue;
        std::cout<<graph.key(call.source)<<'\t'<<call.line<<'\t'<<call.column<<'\t'<<graph.key(call.target)<<'\n';
    }
    return std::cout?0:1;
}
