#pragma once
#include "stream.hpp"
#include "methods.hpp"
#include <tree_sitter/api.h>
#include <list>
#include <memory>

namespace ct::local {
void load_pack(const fs::path& path);
const TSLanguage* grammar(const File& file);
using Tree=std::unique_ptr<TSTree,decltype(&ts_tree_delete)>;
struct Metrics : extra::TokenStats {
    size_t autoNative=0,autoTree=0;
    size_t full=0,incremental=0,hits=0,fallback=0,oversized=0,errors=0,added=0,evictions=0;
    MethodStats methods;
    uint64_t parse_ns=0;
};
struct Result {
    Tree tree{nullptr,ts_tree_delete};
    TSInputEdit edit{};
    bool edited=false;
    Id ranges=0;
};

// Trees and old UTF-8 buffers belong to one live local session only.
// The two cache limits count entries and source bytes, not allocator overhead.
class Parser final : public Syntax {
    struct Entry {
        File file;
        Tree tree;
        uint64_t settings=0;
        Methods methods;
    };
    Result prepared;
    std::string preparedPath;
    std::list<Entry> cache;
    size_t bytes=0,limit,treeLimit;
    bool cacheMethods,automatic;
    std::unique_ptr<TSParser,decltype(&ts_parser_delete)> parser{ts_parser_new(),ts_parser_delete};
    Result parse(const File& file,uint64_t settings=0);
public:
    Metrics metrics;
    explicit Parser(size_t budget,bool reuse,size_t maxTree,bool choose=false)
        :limit(budget),treeLimit(maxTree),cacheMethods(reuse),automatic(choose) {}
    Methods* prepare(const File& file,uint64_t settings) override;
    void augment(const File& file,std::vector<Node>& nodes) override;
    void inspect(const File& file,std::ostream& out,const Languages* languages);
    void clear() { cache.clear(); bytes=0; prepared={}; preparedPath.clear(); }
    void forget(Text path);
    size_t cached() const { return cache.size(); }
    size_t retained() const { return bytes; }
};

std::vector<Node> outline(const File& file,TSNode root);
}
