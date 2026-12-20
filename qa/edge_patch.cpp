// Compare sparse graph edits against independent publications in both codecs.
#include "stream.hpp"
#include <cstdlib>
#include <random>
#include <stdexcept>
#include <unistd.h>

namespace {
using namespace ct;

// Do not allow an invalid padding run to hide trailing garbage.
void padding_check() {
    std::array<Id,1> value{};
    std::string block;
    codec::block(block,{reinterpret_cast<const char*>(value.data()),sizeof(Id)},sizeof(Id),true);
    if (block.size()!=32) throw std::runtime_error("bad padded length");
    block.back()=1;
    try {
        codec::decode(block,1,sizeof(Id),value,true);
    } catch (const std::runtime_error&) {
        return;
    }
    throw std::runtime_error("corrupt padded block accepted");
}

// Keep site order fixed so each patch has a predictable global coordinate.
Graph fixture(Id count,std::mt19937& random) {
    Graph graph;
    for (Id i=0;i<count;++i)
        graph.nodes.push_back({"x",i+1,1,"method"+std::to_string(i),"method","()","test"});
    for (Id i=0;i<2*count;++i) {
        Id target=random()%count;
        graph.edges.push_back({i/2,target,{i/2+1,Id(1+i%2),graph.nodes[target].name,"bound"}});
    }
    return graph;
}

// The cold builder must recompute each compressed table and both edge orders.
void write_graph(const fs::path& path,const Graph& input,Text metadata) {
    bool sent=false;
    auto declare=[&](const Declare& add) {
        for (const auto& node:input.nodes) add(node);
    };
    auto next=[&](Graph& group) {
        if (sent) return false;
        group=input;
        sent=true;
        return true;
    };
    auto meta=[&](Counts){return std::string(metadata);};
    publish_stream(path,Id(input.nodes.size()),declare,next,meta,{},true);
}

// Exercise both shift directions over a partial final page. More than one
// page of sites leaves one endpoint and joins a distant populated bucket.
void distant(const fs::path& root,bool backwards) {
    std::mt19937 random(78213);
    auto graph=fixture(4099,random);
    Id first=backwards ? Id(graph.nodes.size()-1) : 0;
    Id last=backwards ? 0 : Id(graph.nodes.size()-1);
    std::vector<CallPatch> patch;
    for (Id i=0;i<codec::rows+7;++i) {
        auto& edge=graph.edges[i];
        edge.target=first;
        edge.site.name=graph.nodes[first].name;
        auto& change=patch.emplace_back(i,edge).replacement;
        change.target=last;
        change.site.name=graph.nodes[last].name;
    }
    auto base=root/"base";
    write_graph(base,graph,"initial");
    Snapshot previous(base);
    for (const auto& change:patch) graph.edges[change.index]=change.replacement;
    write_graph(root/"cold",graph,"changed");
    PatchStats stats;
    if (!previous.patch_calls(root/"new",base,"changed",patch,stats) ||
        stats.nodeBlocks<2 || stats.reverseBlocks<2)
        throw std::runtime_error("expected multi-page reverse patch");
    Snapshot result(root/"new");
    result.verify();
    if (result.encoded()!=Snapshot(root/"cold").encoded())
        throw std::runtime_error("shift differs from cold graph");
}

// Exercise multiple simultaneous moves, many-to-one calls and empty buckets.
void compare(const fs::path& root,Id count,std::mt19937& random) {
    auto graph=fixture(count,random);
    auto base=root/"0";
    write_graph(base,graph,"initial");
    Snapshot previous(base);
    previous.verify();
    // The compact and padded layouts share a wire revision but differ in placement.
    auto header=previous.range().field<Header>();
    if (header.version!=(count>=4096 ? 263u : 7u))
        throw std::runtime_error("unexpected dense layout");
    for (int run=1;run<=4;++run) {
        auto changed=graph;
        std::vector<CallPatch> patch;
        for (Id i=0;i<graph.edges.size();++i) {
            if (run==1 ? i!=1 : random()%5) continue;
            auto& edge=changed.edges[i];
            edge.target=run==2 ? 0 : random()%count;
            edge.site.name=graph.nodes[edge.target].name;
            ++edge.site.column;
            patch.push_back({i,edge});
        }
        std::shuffle(patch.begin(),patch.end(),random);
        auto cold=root/("cold"+std::to_string(run));
        auto out=root/("out"+std::to_string(run));
        write_graph(cold,changed,"changed");
        PatchStats stats;
        if (!previous.patch_calls(out,base,"changed",patch,stats) || !stats.callBlocks ||
            (run==1 && stats.callBlocks!=1)) throw std::runtime_error("unexpected call blocks");
        Snapshot result(out);
        result.verify();
        if (result.encoded()!=Snapshot(cold).encoded()) throw std::runtime_error("cold graph differs");
    }
    auto unsupported=graph.edges.front();
    unsupported.site.name="not interned";
    PatchStats stats;
    if (previous.patch_calls(root/"bad",base,"changed",{{0,unsupported}},stats) || fs::exists(root/"bad"))
        throw std::runtime_error("unsupported call published");
}
}

// Cover partial final blocks, compact snapshots and padded dense indexes.
int main() {
    auto name=(ct::fs::temp_directory_path()/"ct-edges-XXXXXX").string();
    if (!mkdtemp(name.data())) throw std::runtime_error("mkdtemp");
    try {
        padding_check();
        distant(ct::fs::path(name)/"left",false);
        distant(ct::fs::path(name)/"right",true);
        std::mt19937 random(123456);
        for (ct::Id n:{257,4097}) compare(ct::fs::path(name)/std::to_string(n),n,random);
    } catch (...) {
        ct::fs::remove_all(name);
        throw;
    }
    ct::fs::remove_all(name);
}
