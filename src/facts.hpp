#pragma once
#include "model.hpp"
#include <memory>
#include <functional>
#include <string_view>

namespace ct {
// A single parser invocation. Local IDs are zero-based indexes into nodes.
// declarations and references are owned binary semantic facts. Never include
// source text, comments, literal bodies or token streams. Only nodes and
// declaration facts participate in export invalidation.
struct Facts {
    std::vector<Node> nodes;
    std::string declarations, references, objects, modules;
    std::vector<std::string> provides, requires_keys;
    // Hardware and structural evidence is file-local. Source UINT32_MAX denotes
    // its final module vertex, appended after syntax-only declarations.
    std::string hardware;
    Id errors=0;
};

// Add each file's owned declaration facts once, then bind callers selectively.
// 'base' is the first global ID of this file. All views expire after the call.
// Graph outputs from bind use local caller indexes (graph.nodes is the file
// nodes only, initially has no unknowns). Edge targets use global indexes.
struct Resolver {
    virtual ~Resolver()=default;
    virtual void add(std::string_view path, Id base, const Facts& file)=0;
    virtual void bind(std::string_view path, Id base, const Facts& file, Graph& graph) const=0;
};

class Methods;
Facts scan_csharp(const File& file,const std::vector<std::string>& defines,Methods* methods=nullptr,bool tests=false);
// A nonempty qualifier restricts a static lookup to signatures with that owner.
using MethodQuery=std::function<void(std::string_view name,std::string_view owner)>;
void cs_queries(const Facts& facts,const MethodQuery& emit);
using TypeLookup=std::function<bool(std::string_view)>;
struct AssemblyScope {
    std::string_view name;
    bool ambiguous=false;
};
using AssemblyLookup=std::function<AssemblyScope(std::string_view)>;
std::unique_ptr<Resolver> cs_resolver(TypeLookup external={},AssemblyLookup assembly={});
// The semantic pipeline owns a file module to receive import-time calls.
inline constexpr std::string_view python_module_calls_fact = R"("pythonModuleCalls":true)";
Facts scan_python(const File& file,bool moduleCalls=false);
std::unique_ptr<Resolver> py_resolver();
bool shell_template(std::string_view path, std::string_view source);
Facts scan_shell(const File& file);
Facts scan_erlang(const File& file);
Facts scan_java(const File& file,Methods* methods=nullptr,bool tests=false);
std::string modern_provider(std::string_view path);
Facts scan_swift(const File& file);
Facts scan_modern(const File& file);
std::string scripts_provider(std::string_view path);
Facts scan_scripts(const File& file);
std::string markup_provider(std::string_view path);
Facts scan_markup(const File& file);
std::string business_provider(std::string_view path);
Facts scan_business(const File& file);
std::string document_provider(std::string_view path);
Facts scan_document(const File& file);
std::string template_provider(std::string_view path);
Facts scan_template(const File& file);
std::string ir_provider(std::string_view path);
Facts scan_assembly(const File& file);
Facts scan_ir(const File& file);
bool objective_c(const File& file);
struct Syntax;
Facts scan_apple(File active,const std::vector<std::string>& defines={},Syntax* syntax=nullptr);
// Last resort for opted-in, unregistered paths. Only within-file calls.
Facts scan_inferred(const File& file);
Facts scan_extra(const File& file,const std::vector<std::string>& defines={});
std::unique_ptr<Resolver> extra_resolver();
// Returns provider (native-typescript etc.) or empty when unsupported.
std::string extra_provider(std::string_view path);
}
