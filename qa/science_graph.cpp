// Count actual cross-file targets without exporting large proof graphs to JSON.
#include "snapshot.hpp"
#include <iostream>
#include <map>
#include <set>

// Package roots supplied after the graph directory are dependencies to
// exclude on the source side only, e.g. Mathlib Batteries Init Lean Std.
static bool dependency(ct::Text path,const std::set<ct::Text>& packages) {
    return packages.contains(path.substr(0,path.find_first_of("/.")));
}

// Interned offsets can differ across blocks. Compare the underlying paths.
int main(int argc,char** argv) {
    if (argc<2) return 2;
    ct::Snapshot graph(argv[1]);
    graph.verify();
    std::set<ct::Text> packages(argv+2,argv+argc);
    std::map<ct::Text,uint64_t> cross,external,miss,kinds;
    // A compact table of file offsets avoids decompressing a random
    // target page for every edge. Only misses need the source kind.
    std::vector<ct::Id> files(graph.size());
    for (ct::Id i=0;i<graph.size();++i) {
        auto node=graph.node(i);
        files[i]=node.file;
        if (!packages.empty() && dependency(graph.text(node.file),packages)) files[i]=ct::unknown;
        else ++kinds[graph.text(node.kind)];
    }
    for (ct::Id i=0;i<graph.sites();++i) {
        auto call=graph.call(i);
        auto source=files[call.source];
        if (source==ct::unknown) continue;
        if (call.target==ct::unknown) {
            auto name=graph.text(call.name);
            if (graph.text(graph.node(call.source).kind)=="lean-import")
                ++miss[name.starts_with("Mathlib.") || name=="Mathlib"?"Mathlib":"other import"];
            else if (graph.text(call.reason)=="ambiguous") ++miss["ambiguous"];
            else ++miss[name.find('.')==ct::Text::npos?"short":"qualified"];
            continue;
        }
        auto target=files[call.target];
        if (target==ct::unknown) ++external[graph.text(call.reason)];
        else if (source!=target && graph.text(source)!=graph.text(target))
            ++cross[graph.text(call.reason)];
    }
    for (auto [name,count]:cross) std::cout<<"cross "<<name<<' '<<count<<'\n';
    for (auto [name,count]:external) std::cout<<"external "<<name<<' '<<count<<'\n';
    for (auto [name,count]:miss) std::cout<<"miss "<<name<<' '<<count<<'\n';
    for (auto [name,count]:kinds) std::cout<<"node "<<name<<' '<<count<<'\n';
}
