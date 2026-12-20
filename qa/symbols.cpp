// Independent regression checks for graph-assisted summary projection.
#include "fact_store.hpp"
#include "facts.hpp"
#include <cstdlib>
#include <unistd.h>

namespace {
using namespace ct;

// Optional corpus audit. Read every independent CTFACT frame and compare the
// exact declaration bytes to its projected counterpart, outside timed updates.
void audit(const fs::path& folder) {
    using namespace ct::storage;
    Spool spool;
    Options options;
    options.previous=folder;
    Files files;
    load_cache(options,spool);
    if (!spool.symbols) throw std::invalid_argument("expected an incremental snapshot");
    inflate(options,files,spool);
    size_t projected=0,bytes=0;
    for (auto& [path,unit]:files) {
        auto facts=unpack(path,hydrate(path,unit,spool,options.semantic));
        auto read=declarations_only(path,unit,*spool.graph);
        if (facts.declarations!=read.declarations || facts.modules!=read.modules)
            throw std::runtime_error("summary mismatch in "+path);
        if (unit.priorSummary.front()==1) ++projected;
        bytes+=unit.priorSummary.size();
    }
    std::printf(R"({"verified":%zu,"projected":%zu,"summaryBytes":%zu})" "\n",
                files.size(),projected,bytes);
}

// Distinct owners and overloads have independent keys. Only declarations
// with identical evidence share a local occurrence counter.
void identities(const fs::path& folder) {
    Graph graph;
    graph.nodes={
        {"a.cs",1,1,"M","method","A.M(int)","native-csharp"},
        {"a.cs",2,1,"M","method","B.M(int)","native-csharp"},
        {"a.cs",3,1,"M","method","A.M(string)","native-csharp"},
        {"a.cs",4,1,"M","method","A.M(int)","native-csharp"},
        {"b.cs",1,1,"M","method","A.M(int)","native-csharp"}
    };
    publish(folder/"before",graph,"{}");
    Snapshot before(folder/"before");
    for (auto& n:graph.nodes) ++n.line;
    graph.nodes.insert(graph.nodes.begin(),{"a.cs",1,1,"C","class","C","native-csharp"});
    publish(folder/"after",graph,"{}");
    Snapshot after(folder/"after");
    for (Id i=0;i<before.size();++i) {
        auto key=stable_id(before,i);
        if (key.size()!=32 || key!=stable_id(after,i+1)) throw std::runtime_error("unstable declaration");
        for (Id j=0;j<i;++j)
            if (key==stable_id(before,j)) throw std::runtime_error("symbol identity collision");
    }
}

// Retain full declarations for comparison. Only the graph goes to disk.
void roundtrip(const fs::path& folder) {
    auto facts=scan_csharp({"Library.cs",R"(
        namespace Lib {
            public class Box {
                public static int field;
                public T Map<T>(T value, int scale = 2) {
                    int Local(int arg) { return arg + scale; }
                    return value;
                }
                public int Map(int value) { return value; }
            }
        }
    )"},{});
    if (facts.errors || facts.nodes.size()!=4) throw std::runtime_error("unexpected parser fixture");
    Graph graph;
    graph.nodes=facts.nodes;
    publish(folder,graph,"{}");
    Snapshot snapshot(folder);
    Writer raw;
    raw.text(facts.declarations);
    raw.text("opaque module");
    raw.text("typed prefix");
    auto packed=pack_summary(facts,raw.data);
    auto count=Id(facts.nodes.size());
    if (packed.at(0)!=1 || unpack_summary(packed,snapshot,0,count)!=raw.data)
        throw std::runtime_error("C# projection did not round-trip");

    // A mismatched node name must force a lossless generic record.
    facts.nodes.at(1).name="other";
    auto fallback=pack_summary(facts,raw.data);
    if (fallback.at(0)!=0 || unpack_summary(fallback,snapshot,0,count)!=raw.data)
        throw std::runtime_error("generic summary did not round-trip");

    try {
        unpack_summary(packed,snapshot,0,count-1);
    } catch (const std::runtime_error&) {
        return;
    }
    throw std::runtime_error("accepted a projection beyond the file boundary");
}
}

// With no arguments, create and clean up an isolated fixture.
int main(int argc,char** argv) {
    if (argc==2) {
        audit(argv[1]);
        return 0;
    }
    if (argc!=1) throw std::invalid_argument("usage: symbols-test [snapshot]");
    auto name=(ct::fs::temp_directory_path()/"ct-symbols-XXXXXX").string();
    if (!mkdtemp(name.data())) throw std::runtime_error("mkdtemp");
    try {
        identities(name);
        roundtrip(ct::fs::path(name)/"snapshot");
    } catch (...) {
        ct::fs::remove_all(name);
        throw;
    }
    ct::fs::remove_all(name);
}
