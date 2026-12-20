#pragma once
#include "methods.hpp"
#include "stream.hpp"

namespace ct {
// One caller-owned hot file for consecutive native stream updates. Store
// fingerprints, coordinate rows and the project-relative path, never source
// text. The cache may span snapshots but must not be shared across threads.
class NativeTokenCache final: public Syntax {
    struct Span {
        uint64_t digest;
        Id size;
        bool directive;
        bool operator==(const Span&) const=default;
    };
    using Spans=std::vector<Span>;
    Spans previous,work;
    std::string path;
    uint64_t settings=0;
    Methods methods;
    MethodStats ignored;
    extra::TokenStats measured;

    bool partition(Text text);
    extra::TokenEdit locate(Text text) const;
    Methods* prepare(const File& file,uint64_t key) override;
    // Native tokenization leaves declarations and snapshot format unchanged.
    void augment(const File&,std::vector<Node>&) override {}
public:
    NativeTokenCache()=default;
    NativeTokenCache(const NativeTokenCache&)=delete;
    NativeTokenCache& operator=(const NativeTokenCache&)=delete;
    // Cumulative counts cover only files eligible for native token caching.
    extra::TokenStats stats() const { return measured; }
};
}
