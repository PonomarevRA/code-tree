#pragma once
#include "facts.hpp"

namespace ct {
// Report semantic lookups without mutating the live resolver. The owner may
// add providers between passes and discard a provisional result.
using CsDemand=std::function<void(std::string_view prefix,std::string_view key)>;
// Sparse readers already know the declaration count from the index and have
// no reason to manufacture Nodes with file names and source positions.
struct CsDeclarationSink : Resolver {
    virtual void add_summary(std::string_view path,Id base,Id count,const std::string& data)=0;
};
std::unique_ptr<CsDeclarationSink> cs_demand_resolver(AssemblyLookup assembly,CsDemand request);
}
