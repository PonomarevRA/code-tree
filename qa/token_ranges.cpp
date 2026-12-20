// Same-process stream driver. Each revision gets a newly opened input stream.
#include "native_tokens.hpp"
#include <chrono>
#include <clocale>
#include <fstream>
#include <iostream>

using namespace ct;

// Time a single ingest including snapshot publication. Stats are deltas,
// so reusing zero tokens on fallback is distinguishable from a prior hit.
static void run(const fs::path& folder,const char* input,Options options,NativeTokenCache& cache) {
    std::ifstream file(input,std::ios::binary);
    auto before=cache.stats();
    auto start=std::chrono::steady_clock::now();
    stream(file,folder,options);
    auto elapsed=std::chrono::steady_clock::now()-start;
    auto after=cache.stats();
    std::cout<<"{\"wallNs\":"<<std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count()
             <<",\"lexBytes\":"<<after.lexBytes-before.lexBytes
             <<",\"tokensLexed\":"<<after.tokensLexed-before.tokensLexed
             <<",\"tokensReused\":"<<after.tokensReused-before.tokensReused<<"}\n";
}

// Start with either an empty graph or the specified project snapshot.
// In both cases read the same sequence of single-file CTSTREAM1 inputs.
int main(int argc,char** argv) {
    if (argc<4) return 2;
    if (!std::setlocale(LC_CTYPE,"C.UTF-8")) std::setlocale(LC_CTYPE,"en_US.UTF-8");
    NativeTokenCache cache;
    Options options;
    options.incremental=options.semantic=true;
    Text mode=argv[2];
    if (mode=="cache") options.tokenCache=&cache;
    else if (mode!="plain" && mode!="cold") return 2;
    int first=3;
    if (Text(argv[first])=="--base") {
        if (argc<6 || mode=="cold") return 2;
        options.previous=argv[4];
        first=5;
    }
    for (int i=first;i<argc;++i) {
        auto folder=fs::path(argv[1])/std::to_string(i-first);
        run(folder,argv[i],options,cache);
        if (mode!="cold") options.previous=folder;
    }
}
