#pragma once
#include "../../include/code_tree.h"
#include "facts.hpp"
#include <map>
#include <string_view>

namespace ct {
// Registration belongs to an ingest or a live local session, never the process.
struct GrammarHints;
struct Language {
    std::string provider;
    uint32_t revision;
    ct_parse_file parse;
    ct_augment_file augment;
    void* context;
    bool v2=false;
    bool noDocs=false;
    std::shared_ptr<const GrammarHints> hints{};
    bool primary() const { return parse || hints; }
    Facts scan(const File& file) const;
    void extend(const File& file,Facts& facts,bool semantic) const;
};

class Languages {
    std::map<std::string,std::vector<Language>,std::less<>> entries;
    size_t size=0;
public:
    void add(const ct_language& descriptor);
    void guide(std::string_view suffix,const File& grammar);
    void extend(const File& file,Facts& facts,bool semantic) const;
    const Language* lookup(std::string_view path) const;
    std::string manifest() const;
    const Languages* active() const { return entries.empty()?nullptr:this; }
};

inline const Language* registered(const Languages* languages,std::string_view path) {
    return languages?languages->lookup(path):nullptr;
}
}
