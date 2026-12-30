#include "languages/registry.hpp"
#include "pipeline/stages.hpp"
#include "input_summary.hpp"
#include "../../include/code_tree.h"
#include <iomanip>
#include <sstream>

namespace ct {
// Count accepted inputs independently of parser errors in the graph metadata.
std::string InputSummary::json() const {
    if (!known) return R"({"status":"unknown"})";
    constexpr std::array labels={"binary","invalid-utf8","invalid-wide","nontext"};
    std::array<size_t,size_t(Reason::count)> counts{};
    for (auto& entry:skipped) ++counts[size_t(entry.second)];
    std::ostringstream out;
    out << R"({"status":"known","inputs":)" << accepted+skipped.size()
        << R"(,"accepted":)" << accepted << R"(,"skipped":)" << skipped.size() << R"(,"reasons":{)";
    bool first=true;
    for (size_t i=0;i<counts.size();++i) {
        if (!counts[i]) continue;
        if (!first) out << ',';
        out << quote(labels[i]) << ':' << counts[i];
        first=false;
    }
    return out.str()+"}}";
}
}

namespace ct::pipeline {
using namespace storage;
namespace {
// File-local diagnostics never include source text. Count every event even
// when the display budget only permits a prefix of the failed files.
struct Diagnostics {
    static constexpr size_t limit=100;
    size_t failed=0,events=0;
    std::ostringstream issues;

    void add(const std::string& path,const Unit& unit,Text language,Spool& spool) {
        events+=unit.errors;
        if (++failed>limit) return;
        if (failed>1) issues<<',';
        bool python=language=="native-python";
        issues<<R"({"path":)"<<quote(path)<<R"(,"provider":)"<<quote(language)
              <<R"(,"code":)"<<quote(python?"PYTHON_ANALYSIS":"NATIVE_ANALYSIS")
              <<R"(,"count":)"<<unit.errors;
        auto facts=unit.lazy?declarations_only(path,unit,*spool.graph):unpack(path,spool.load(unit.slice));
        if (python) {
            Text data=facts.declarations;
            if (data.starts_with("PYE1") && data.size()==12) {
                Reader location{data.substr(4)};
                issues<<R"(,"line":)"<<location.number()<<R"(,"column":)"<<location.number();
            }
        } else if (!facts.modules.empty()) {
            Reader record{facts.modules};
            if (record.text()=="diagnostic-v1") {
                issues<<R"(,"reason":)"<<quote(record.text());
                issues<<R"(,"line":)"<<record.number()<<R"(,"column":)"<<record.number();
            }
        }
        issues<<'}';
    }

    void append(std::ostream& out) const {
        if (!failed) return;
        out<<R"(,"diagnostics":{"errorCount":)"<<events<<R"(,"failedFileCount":)"<<failed
           <<R"(,"truncated":)"<<(failed>limit?"true":"false")<<R"(,"issues":[)"<<issues.str()<<"]}";
    }
};
}

// Freeze file metadata while lazy summaries are still mapped. Only final
// graph counts depend on the later streaming link pass.
std::function<std::string(Counts)> metadata(const Files& files,const Options& options,Spool& spool) {
    Diagnostics diagnostics;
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
        if (unit.errors) diagnostics.add(path,unit,language,spool);
    }
    std::ostringstream out;
    out << R"(,"providers":{)";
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
    diagnostics.append(out);
    out<<'}';
    return [digest,tail=out.str()](Counts counts) {
        std::ostringstream json;
        json << R"({"format":"CTG1","manifestFnv64":")" << std::hex << std::setw(16)
             << std::setfill('0') << digest << std::dec << R"(","nodes":)" << counts.nodes
             << R"(,"edges":)" << counts.edges << R"(,"unresolved":)" << counts.unresolved << tail;
        return json.str();
    };
}

}
