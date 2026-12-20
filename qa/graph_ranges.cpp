// Measure the largest ordinary allocation after opening a pinned generation.
// The same probe can be compiled against the previous reader for comparison.
#include "archive_session.hpp"
#include <atomic>
#include <cstdlib>
#include <iostream>

static std::atomic<size_t> peak{0};
void* operator new(std::size_t n) {
    auto prior=peak.load();
    while (prior<n && !peak.compare_exchange_weak(prior,n)) {}
    if (auto p=std::malloc(n?n:1)) return p;
    throw std::bad_alloc();
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p,std::size_t) noexcept { std::free(p); }

// Keep a key and an interned view across cache evictions and a full scan.
int main(int argc,char** argv) {
    if (argc!=2) return 2;
    ct::fs::path path=argv[1];
    ct::ArchiveView view(path,16384);
    ct::ArchiveSession session(&view,path);
    auto bytes=view.size("graph.ctg");
    peak.store(0);
    ct::Snapshot graph(path);
    if (!graph.size()) return 3;
    auto name=graph.text(graph.node(0).name);
    std::string copy(name);
    auto last=graph.key(graph.size()-1);
    auto opening=peak.load();
    graph.verify();
    if (name!=copy || graph.find(last)!=graph.size()-1) return 4;
    auto largest=peak.load();
    std::cout<<"{\"graphBytes\":"<<bytes<<",\"nodes\":"<<graph.size()
             <<",\"edges\":"<<graph.edges()<<",\"openMax\":"<<opening
             <<",\"verifyMax\":"<<largest<<"}\n";
}
