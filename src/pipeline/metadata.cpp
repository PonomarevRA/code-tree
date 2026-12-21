#include "languages/registry.hpp"
#include "pipeline/stages.hpp"
#include "../../include/code_tree.h"
#include <iomanip>
#include <sstream>

namespace ct::pipeline {
using namespace storage;
// Stable path order makes a full rebuild byte-identical to the same final change set.
std::string metadata(const Files& files,const Options& options,Counts counts) {
    uint64_t digest=14695981039346656037ULL;
    size_t recognized=0,abstained=0,rejected=0;
    std::map<std::string,std::pair<size_t,size_t>> providers;
    for (auto& [path,unit]:files) {
        digest=hash(path,digest)^unit.fingerprint;
        auto language=options.semantic?project_provider(path):std::string{};
        if (unit.objc) language="native-objc";
        if (language.empty() && !unit.inferredV) language=provider(path);
        if (language.empty()) {
            if (auto parser=registered(options.languages,path);parser && parser->parse)
                language=parser->provider;
        }
        if (language.empty()) {
            language="native-inferred";
            if (unit.errors) ++rejected;
            else if (unit.count) ++recognized;
            else ++abstained;
        }
        auto& [total,errors]=providers[language];
        ++total;
        errors+=unit.errors;
    }
    std::ostringstream out;
    out << R"({"format":"CTG1","manifestFnv64":")" << std::hex << std::setw(16)
        << std::setfill('0') << digest << std::dec << R"(","nodes":)" << counts.nodes
        << R"(,"edges":)" << counts.edges << R"(,"unresolved":)" << counts.unresolved
        << R"(,"providers":{)";
    bool first=true;
    for (auto& [name,values]:providers) {
        if (!first) out<<',';
        first=false;
        out<<quote(name)<<R"(:{"files":)"<<values.first<<R"(,"errors":)"<<values.second<<'}';
    }
    if (options.syntax) out<<R"(},"syntax":"tree-sitter","semantic":true,"defines":[)";
    else if (options.semantic) out<<R"(},"semantic":true,"defines":[)";
    else out<<R"(},"defines":[)";
    for (size_t i=0;i<options.defines.size();++i) {
        if (i) out<<',';
        out<<quote(options.defines[i]);
    }
    out<<']';
    if (options.semantic && providers.contains("native-python")) out<<','<<python_module_calls_fact;
    if (options.structure) {
        out<<R"(,"structure":true)";
        if (options.structure!=CT_BLOCK_ALL) out<<R"(,"structureBlocks":)"<<options.structure;
    }
    if (options.probabilistic) out<<R"(,"probabilistic":true)";
    if (options.infer)
        out<<R"(,"inference":{"recognized":)"<<recognized<<R"(,"abstained":)"<<abstained
           <<R"(,"rejected":)"<<rejected<<'}';
    out<<'}';
    return out.str();
}

}
