#pragma once
#include "fact_store.hpp"
#include "objects_facts.hpp"

namespace ct::storage::resolution {
inline constexpr Text typed_magic="CTBIND03";

// Only these providers use nominal types, barrel aliases and import claims.
inline bool typed_provider(Text path) {
    auto lang=provider(path);
    return lang=="native-java" || lang=="native-typescript" || lang=="native-javascript";
}

// Read only the declaration prefix. Types and parent references share a
// posting so a receiver also finds implementations outside its import tree.
// Alias keys are bidirectional for chains through multiple barrel files.
template<class Emit>
void object_keys(const Facts& facts,bool returns,Emit emit) {
    if (facts.objects.empty()) return;
    Reader all{facts.objects};
    Reader in{all.text()};
    while (!in.empty()) {
        auto flags=in.number();
        in.number();
        auto key=in.text(),result=in.text();
        in.number();
        in.number();
        if (flags&(objects::type|objects::alias|objects::parent|objects::implements)) emit(key);
        if (!result.empty() && ((flags&objects::alias) ||
            (returns && !(flags&(objects::parent|objects::implements))))) emit(result);
    }
}

// Store nominal dependencies in the existing sorted provider set. Query
// both conflicting modules so a duplicate can never expose a hidden import.
inline void index_dependencies(Text path,Facts& facts) {
    if (!typed_provider(path) || facts.nodes.empty()) return;
    if (provider(path)=="native-java") {
        Reader modules{facts.modules};
        std::string name="module:J:";
        if (!modules.empty() && modules.text()=="package") {
            name+=modules.text();
            name+='.';
        }
        name+=fs::path(path).stem().string();
        facts.provides.push_back(std::move(name));
    } else facts.provides.push_back("module:T:"+std::string(path.substr(0,path.rfind('.'))));
    object_keys(facts,false,[&](Text key){ facts.provides.emplace_back("obj:"+std::string(key)); });
}
}
