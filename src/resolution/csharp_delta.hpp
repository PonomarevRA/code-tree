#pragma once
#include "csharp_wire.hpp"
#include "fact_store.hpp"
#include <unordered_set>

namespace ct::storage::resolution {
namespace csharp_delta {
// Views borrow the two packed declaration strings for one comparison only.
struct Cursor : Reader {
    Text name;
    Id ordinal() { return number(); }
    void method(Id) {
        text(); // declaring type
        name=text();
    }
};

// Compare exact signatures, including overload order, visibility, constraints
// recorded by the scanner and explicit slots. A file-local node ID can move
// after an insertion without changing what another file can call.
struct Surface {
    Text header;
    std::vector<std::pair<Id,Text>> context;
    std::map<Text,std::vector<Text>> methods;
    std::unordered_set<Text> locals;

    explicit Surface(Text declarations) {
        Cursor row{{declarations},{}};
        cs::declaration_header(row);
        header=declarations.substr(0,declarations.size()-row.data.size());
        while (!row.empty()) {
            Id id=row.number();
            Text start=row.data;
            cs::declaration_body(row,id);
            auto payload=start.substr(0,start.size()-row.data.size());
            if (id==cs::type_record) context.emplace_back(id,payload.substr(sizeof(Id)));
            else if (id==unknown) context.emplace_back(id,payload);
            else if (Reader{payload}.number()!=unknown) locals.insert(row.name);
            else methods[row.name].push_back(payload.substr(sizeof(Id)));
        }
    }

    // Ordinal translation matches duplicate signatures by occurrence. A local
    // function can acquire the same identity as a member without moving it.
    // Rebind callers of shared names, including explicit interface slots.
    void seed_collisions(std::unordered_set<std::string>& seeds) const {
        for (Text name:locals)
            if (methods.contains(name)) seeds.emplace("cs:m:"+std::string(name));
    }
};
}

// All C# lookup paths record the invoked name, even for unresolved, ambiguous
// and virtual sites. Only narrow that dimension when the type and field
// environment is identical. Unknown providers use the full invalidation path.
inline bool method_delta(const std::string& path,const Unit& fresh,const Facts& facts,
                         Spool& spool,const Options& options,std::unordered_set<std::string>& seeds) {
    if (!spool.relative || !path.ends_with(".cs") || !fresh.priorFacts.size ||
        options.languages || options.syntax || options.structure || facts.errors ||
        facts.declarations.empty() || !facts.objects.empty() || !facts.modules.empty()) return false;
    auto previous=unpack(path,spool.load(fresh.priorFacts));
    if (previous.errors || previous.declarations.empty() ||
        !previous.objects.empty() || !previous.modules.empty()) return false;
    csharp_delta::Surface before(previous.declarations),after(facts.declarations);
    before.seed_collisions(seeds);
    after.seed_collisions(seeds);
    if (before.header!=after.header || before.context!=after.context) return false;
    for (const auto& [name,overloads]:before.methods) {
        auto match=after.methods.find(name);
        if (match==after.methods.end() || match->second!=overloads)
            seeds.emplace("cs:m:"+std::string(name));
    }
    for (const auto& [name,_]:after.methods)
        if (!before.methods.contains(name)) seeds.emplace("cs:m:"+std::string(name));
    return true;
}
}
