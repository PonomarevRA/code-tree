#pragma once
#include "report.hpp"
#include <set>

namespace ct::trace {
// Empty means the value itself. '*' is a request for every tracked field
// at a persistence boundary. '[]' distinguishes an element from its sequence.
struct Projections {
    std::set<std::string,std::less<>> owned;

    // Intern only compound paths. The common single name already lives in
    // a pinned file, so it needs neither a copy nor an allocation per node.
    Text prepend(Text name,Text suffix) {
        if (suffix.empty() || suffix=="*") return name;
        return *owned.emplace(std::string(name)+"."+std::string(suffix)).first;
    }

    // Matching a prefix must not conflate Id with Id2.
    static bool matches(Text path,Text prefix) {
        return path==prefix || (path.size()>prefix.size() && path.starts_with(prefix)
                                && path[prefix.size()]=='.');
    }

    // Consume one known projection. A wildcard represents the entire object.
    static Text tail(Text path,Text prefix) {
        if (path.empty() || path=="*" || path.size()<=prefix.size()) return {};
        return path.substr(prefix.size()+1);
    }

    // The sequence itself survives materialization, but First returns an item.
    static bool item(Text relation,Text name) {
        return relation=="element" || (relation=="terminal" && !name.starts_with("To"));
    }
};
}
