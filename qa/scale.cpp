// Exercise the production publisher and mapped reader without measuring source analysis.
#include "stream.hpp"
#include <iostream>

namespace {
using namespace ct;
constexpr Id count=1000000;
constexpr Id deltas[]={1,17,1009};

// Construct the same resident declaration for either publication path.
Node method(Id i) {
    std::string name="method"+std::to_string(i);
    return {"demo.cs",i+1,1,name,"method",name+"()","synthetic"};
}

// The offsets give every node three successors and predecessors, including wraparound.
void fill(Graph& g,Id start,Id end,bool declared=false) {
    g.nodes.reserve(end-start);
    g.edges.reserve((end-start)*3);
    for (Id i=start;i<end;++i) {
        if (declared) g.nodes.emplace_back();
        else g.nodes.push_back(method(i));
        Id column=10;
        for (Id delta:deltas) {
            Id other=(i+delta)%count;
            g.edges.push_back({i-start,other,{i+1,column,"method"+std::to_string(other),"generated"}});
            column+=20;
        }
    }
}
constexpr char metadata[]=R"({"synthetic":true,"nodes":1000000,"edges":3000000,"unresolved":0})";

// Compare identical graph topology under one batch and bounded production groups.
void generate(const fs::path& folder,bool streaming) {
    if (!streaming) {
        Graph graph;
        fill(graph,0,count);
        publish(folder,graph,metadata);
        return;
    }
    Id cursor=0;
    auto next=[&](Graph& group) {
        if (cursor==count) return false;
        Id end=std::min(cursor+1024,count);
        fill(group,cursor,end,true);
        cursor=end;
        return true;
    };
    auto declarations=[](const Declare& emit) {
        for (Id i=0;i<count;++i) emit(method(i));
    };
    publish_stream(folder,count,declarations,next,[](Counts){return std::string(metadata);});
}

// Validate every endpoint and ordinal independently of the generic consistency check.
void replay(const fs::path& folder) {
    Snapshot s(folder);
    s.verify();
    if (s.size()!=count || s.sites()!=3*count) throw std::runtime_error("count mismatch");
    for (Id i=0;i<count;++i) {
        auto n=s.node(i);
        if (n.line!=i+1 || n.count!=3 || n.incoming!=3) throw std::runtime_error("node mismatch");
        for (Id j=0;j<3;++j) {
            auto c=s.call(n.first+j);
            if (c.source!=i || c.target!=(i+deltas[j])%count || s.text(c.name)!=s.text(s.node(c.target).name))
                throw std::runtime_error("arc mismatch");
        }
    }
    std::cout << s.metadata() << '\n';
}
}

// Keep construction and verification in separate processes for independent RSS peaks.
int main(int argc,char** argv) {
    try {
        if (argc!=3) throw std::invalid_argument("expected build|stream|check DIRECTORY");
        if (ct::Text(argv[1])=="build") generate(argv[2],false);
        else if (ct::Text(argv[1])=="stream") generate(argv[2],true);
        else if (ct::Text(argv[1])=="check") replay(argv[2]);
        else throw std::invalid_argument("unknown operation");
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
