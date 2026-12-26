// Compare unresolved positions in two verified compiler graphs without
// materializing either JSON export or relying on stable node ordinals.
#include "snapshot.hpp"
#include <iostream>
#include <map>
#include <tuple>

namespace {
using namespace ct;
using Location=std::tuple<Text,Id,Id,Text>;
struct Changes {
    std::map<Location,size_t> pending;
    size_t initial=0,remaining=0,added=0,ambiguous=0,uses=0,calls=0,includes=0;
};

// Every graph metadata record starts with its format and input fingerprint.
// Refuse graphs with different inputs, including those with matching sizes.
Text manifest(const Snapshot& graph) {
    constexpr Text prefix=R"({"format":"CTG1","manifestFnv64":")";
    auto data=graph.metadata();
    if (!data.starts_with(prefix) || data.size()<=prefix.size()+16 ||
        data[prefix.size()+16]!='"') throw std::runtime_error("missing graph manifest");
    return data.substr(prefix.size(),16);
}

// Match unresolved observations before resolved ones. A duplicate location
// cannot receive credit for recovery if an unresolved occurrence remains.
void scan(const Snapshot& graph,Changes& rt,Changes& antt,bool baseline,bool resolved) {
    for (Id i=0;i<graph.sites();++i) {
        auto call=graph.call(i);
        if ((call.target!=unknown)!=resolved) continue;
        auto reason=graph.text(call.reason);
        if (reason=="contains") continue;
        auto file=graph.text(graph.node(call.source).file);
        if (!file.ends_with(".rt") && !file.ends_with(".antt"))
            throw std::runtime_error("expected only Rattle and AnTT sources");
        auto& group=file.ends_with(".rt")?rt:antt;
        Location site{file,call.line,call.column,graph.text(call.name)};
        if (baseline) {
            ++group.pending[site];
            ++group.initial;
            continue;
        }
        if (reason=="ambiguous") ++group.ambiguous;
        auto hit=group.pending.find(site);
        if (hit==group.pending.end()) {
            if (!resolved) ++group.added;
            continue;
        }
        if (!--hit->second) group.pending.erase(hit);
        if (!resolved) ++group.remaining;
        else if (reason=="uses") ++group.uses;
        else if (reason=="includes") ++group.includes;
        else if (reason=="lexical-candidate") ++group.calls;
        else throw std::runtime_error("unexpected relation at recovered site");
    }
}

// Record only aggregate counts. No upstream text or local paths are exported.
void report(const Changes& group) {
    size_t absent=0,punctuation=0;
    for (const auto& [key,count]:group.pending) {
        absent+=count;
        if (std::get<3>(key)==":" || std::get<3>(key)=="=") punctuation+=count;
    }
    std::cout<<"{\"before\":"<<group.initial<<",\"stillUnresolved\":"<<group.remaining
             <<",\"uses\":"<<group.uses<<",\"includes\":"<<group.includes
             <<",\"callCandidates\":"<<group.calls<<",\"noLongerObserved\":"<<absent
             <<",\"removedPunctuation\":"<<punctuation<<",\"newUnresolved\":"<<group.added
             <<",\"after\":"<<group.added+group.remaining<<",\"ambiguousAfter\":"<<group.ambiguous<<"}";
}
}

// Keep the baseline mapping alive while its path and spelling views are keys.
int main(int argc,char** argv) try {
    if (argc!=3) throw std::runtime_error("usage: rattle-sites BEFORE CURRENT");
    ct::Snapshot before(argv[1]),after(argv[2]);
    before.verify();
    after.verify();
    if (manifest(before)!=manifest(after)) throw std::runtime_error("different input manifests");
    Changes rt,antt;
    scan(before,rt,antt,true,false);
    scan(after,rt,antt,false,false);
    scan(after,rt,antt,false,true);
    std::cout<<"{\"rt\":";
    report(rt);
    std::cout<<",\"antt\":";
    report(antt);
    std::cout<<"}\n";
} catch (const std::exception& error) {
    std::cerr<<error.what()<<'\n';
    return 1;
}
