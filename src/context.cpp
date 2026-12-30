#include "native_diagnostic.hpp"
#include "header_flags.hpp"
#include "query_literals.hpp"
#include "generated.hpp"
#include "test_frameworks.hpp"
#include "context.hpp"
#include "structure.hpp"
#include "embedded.hpp"
#include "objects.hpp"
#include "wire.hpp"
#include "stream.hpp"
#include <algorithm>
#include <filesystem>

namespace ct {
namespace {
// Cache only the parsed settings so that later source-only updates inherit
// their original build context without retaining scripts or source bodies.
std::string encode(const Project& p) {
    Writer out;
    out.text(p.provider);
    for (auto field:{&p.defines,&p.includes,&p.sources,&p.references}) {
        out.number(Id(field->size()));
        for (auto& value:*field) out.text(value);
    }
    out.text(p.assembly);
    out.number(p.assemblyUncertain);
    for (auto& [name,path]:p.aliases) { out.text(name); out.text(path); }
    return std::move(out.data);
}

Project decode(Text data) {
    Project project;
    Reader in{data};
    project.provider=in.text();
    for (auto field:{&project.defines,&project.includes,&project.sources,&project.references})
        for (Id n=in.number();n;--n) field->emplace_back(in.text());
    project.assembly=in.text();
    project.assemblyUncertain=in.number()!=0;
    while (!in.empty()) {
        auto name=in.text();
        project.aliases.emplace_back(name,in.text());
    }
    return project;
}

// Only configurations of the matching language can affect lexical analysis.
bool applicable(Text source,Text file,Text family) {
    if (source=="native-typescript" || source=="native-javascript") return family=="native-tsconfig";
    if (source=="native-csharp") return file.ends_with(".csproj");
    if (source=="native-c" || source=="native-cpp" || source=="native-metal" || source=="native-objc")
        return file.ends_with(".vcxproj") || file.ends_with("CMakeLists.txt");
    return false;
}
}

Project project_data(Text encoded) { return decode(encoded); }

void Context::restore(const std::string& path,Text encoded) {
    reset_index();
    projects.insert_or_assign(path,decode(encoded));
}

std::string Context::insert(const File& file) {
    reset_index();
    auto [it,inserted]=projects.insert_or_assign(file.path,scan_project(file));
    return encode(it->second);
}

// Follow only statically referenced settings, never a neighboring target's
// compiler flags. Cycles and runaway import depth have bounded cost.
void Context::extend(const Project& root,Project& result,std::set<const Project*>& visited) const {
    if (visited.size()>=64 || !visited.insert(&root).second) return;
    for (auto& ref:root.references) {
        bool settings=ref.ends_with(".props") || ref.ends_with(".targets") || ref.ends_with(".cmake");
        if (!settings) continue;
        auto found=projects.find(ref);
        if (found!=projects.end()) extend(found->second,result,visited);
    }
    for (auto& value:root.defines) result.defines.push_back(value);
    for (auto& value:root.includes) result.includes.push_back(value);
    for (auto& alias:root.aliases) result.aliases.push_back(alias);
}

// The lookup keys borrow normalized paths owned by projects. Invalidate all
// views before mutating their storage, including replacement during an update.
void Context::reset_index() {
    if (!indexed) return;
    directories.clear();
    members.clear();
    indexed=false;
}

// Build once after the settings frames. Scanning a whole target source list
// for each translation unit would be quadratic on large explicit projects.
void Context::build_index() const {
    for (auto& [path,project]:projects) {
        Entry entry{path,&project};
        directories.emplace(Text(path).substr(0,path.rfind('/')+1),entry);
        for (auto& source:project.sources) members.emplace(source,entry);
    }
    indexed=true;
}

// Prefer exact membership. Otherwise walk enclosing directories from the
// nearest to the root. An equal-priority conflict cannot pick arbitrary flags.
Context::Match Context::match(Text path) const {
    if (projects.empty()) return {};
    if (!indexed) build_index();
    // Only Objective-C .m inputs request project settings. MATLAB bypasses this lookup.
    auto language=path.ends_with(".m") ? std::string("native-objc") : provider(path);
    const Project* best=nullptr;
    size_t rank=0;
    bool tie=false;
    auto candidates=[&](const Lookup& lookup,Text key) {
        auto [it,end]=lookup.equal_range(key);
        for (;it!=end;++it) {
            auto [file,project]=it->second;
            if (!applicable(language,file,project->provider)) continue;
            size_t priority=(file.rfind('/')+1)+1;
            if (file=="tsconfig.json" || file.ends_with("/tsconfig.json")) priority+=8192;
            if (priority<rank) continue;
            tie=rank==priority;
            rank=priority;
            best=project;
        }
    };
    candidates(members,path);
    auto dir=path.substr(0,path.rfind('/')+1);
    while (!best) {
        candidates(directories,dir);
        if (dir.empty()) break;
        dir.remove_suffix(1);
        dir=dir.substr(0,dir.rfind('/')+1);
    }
    return {best,tie};
}

// Expose only the identity of the unique owning C# project. Borrowed data
// stays valid throughout a binding pass, after all project frames are loaded.
AssemblyScope Context::assembly_scope(Text path) const {
    auto selected=match(path);
    if (selected.ambiguous || !selected.project) return {{},selected.ambiguous};
    return {selected.project->assembly,selected.project->assemblyUncertain};
}

Project Context::select(Text path) const {
    auto selected=match(path);
    if (selected.ambiguous || !selected.project) return {};
    Project result;
    result.provider=selected.project->provider;
    std::set<const Project*> visited;
    extend(*selected.project,result,visited);
    return result;
}

// Match an explicit alias before a wildcard, then prefer the longest prefix.
// Multiple candidate substitutions stay unresolved without filesystem probes.
std::string resolve_alias(const Project& project,Text specifier) {
    if (specifier.empty() || specifier.size()>1024 || specifier.starts_with('/') ||
        specifier.find_first_of("\\:")!=Text::npos) return {};
    for (const auto& part:fs::path(specifier)) if (part=="..") return {};
    std::string answer;
    size_t score=0;
    for (auto& [pattern,path]:project.aliases) {
        auto star=pattern.find('*');
        Text capture;
        size_t weight=8192;
        if (star==Text::npos) {
            if (pattern!=specifier) continue;
        } else {
            auto prefix=Text(pattern).substr(0,star),suffix=Text(pattern).substr(star+1);
            if (!specifier.starts_with(prefix) || !specifier.ends_with(suffix) ||
                specifier.size()<prefix.size()+suffix.size()) continue;
            weight=star+1;
            capture=specifier.substr(star,specifier.size()-star-suffix.size());
        }
        if (weight<score) continue;
        std::string value=path;
        auto pos=value.find('*');
        if (pos!=Text::npos) value.replace(pos,1,capture);
        if (value.size()>4096 || value.starts_with('/') || value.starts_with("../")) continue;
        for (const auto& part:fs::path(value)) if (part=="..") return {};

        for (Text ext:{".tsx",".ts",".jsx",".js",".mts",".cts",".mjs",".cjs"})
            if (value.ends_with(ext)) { value.resize(value.size()-ext.size()); break; }
        if (score==weight && value!=answer) answer.clear();
        else answer=std::move(value);
        score=weight;
    }
    return answer;
}

// Keep a module's anchor distinct from a declaration at the first token.
void add_module(const File& file,Facts& facts,bool project) {
    // Proof language scanners already export a module for basic-mode imports.
    // Keep its local ID so containment edges survive semantic enrichment.
    if (!project && !facts.nodes.empty()) {
        const auto& last=facts.nodes.back();
        if (last.kind=="module" && last.name==file.path &&
            (last.provider=="native-rattle" || last.provider=="native-antt" ||
             last.provider=="native-lean" || last.provider=="native-agda" ||
             last.provider=="native-idris")) return;
    }
    Id column=1;
    for (auto& node:facts.nodes)
        if (node.line==1 && node.column>=column) column=node.column+1;
    facts.nodes.push_back({file.path,1,column,file.path,project?"project":"module",file.path,provider(file.path)});
}

// Preprocess only the transient source. The cache retains scoped symbols,
// import paths and original coordinates, never a copy of the translated unit.
Facts semantic_headers(File& file,const Project& config,const std::vector<std::string>& defines,Syntax* syntax,
                       uint64_t settings,uint32_t structure,bool inferredV,const HeaderImports* imports) {
    Facts facts;
    auto language=objective_c(file)?std::string("native-objc"):provider(file.path);
    if (auto project=project_provider(file.path);!project.empty()) {
        add_module(file,facts,true);
        return facts;
    }
    if (inferredV || language.empty()) {
        // The caller validated opt-in before dispatch. Do not turn abstentions
        // into apparent declarations by inventing a module for an empty file.
        facts=scan_inferred(file);
        if (syntax) syntax->augment(file,facts.nodes);
        if (!facts.nodes.empty()) {
            add_module(file,facts,false);
            facts.nodes.back().provider="native-inferred";
        }
        return facts;
    }
    auto origin=generated::origin(file,language);
    ScriptArrows arrows;
    Methods* methods=nullptr;
    if (syntax && (language=="native-java" || language=="native-csharp" ||
                   language=="native-typescript" || language=="native-javascript"))
        methods=syntax->prepare(file,settings);
    auto symbols=config.defines;
    symbols.insert(symbols.end(),defines.begin(),defines.end());
    if (language=="native-csharp") {
        for (auto& name:symbols)
            if (auto pos=name.find('=');pos!=std::string::npos) name.resize(pos);
        facts=scan_csharp(file,symbols,methods,true);
    } else if (language=="native-python") facts=scan_python(file,true);
    else if (language=="native-objc" || language=="native-metal") {
        facts=scan_apple(file,symbols,syntax);
        syntax=nullptr; // The Apple scanner owns the active source used for augmentation.
    } else if (language=="native-c" || language=="native-cpp") {
        // A sketch implies Arduino presence. An explicit build definition
        // supplies the real version for sketches with numeric version guards.
        if (embedded::sketch(file.path) && std::none_of(symbols.begin(),symbols.end(),[](const auto& s){
            return s=="ARDUINO" || s.starts_with("ARDUINO=");
        })) symbols.emplace_back("ARDUINO=1");
        if (language=="native-cpp" && !file.path.ends_with(".h")) symbols.emplace_back("__cplusplus=1");
        std::vector<Alias> aliases;
        HeaderEvidence evidence;
        evidence.imports=imports;
        try {
            std::vector<MacroSignature> macros;
            auto includes=preprocess_headers(file,symbols,aliases,language=="native-cpp" ? &macros : nullptr,evidence);
            if (syntax && std::none_of(aliases.begin(),aliases.end(),[](const Alias& alias){ return !alias.name.empty(); }))
                methods=syntax->prepare(file,settings);
            facts=scan_contextual(file,config,aliases,methods,includes,macros);
            Writer data;
            for (auto& inc:includes) {
                data.text(inc.system?"system":"includes");
                data.text(inc.path);
                data.number(inc.line);
                data.number(inc.column);
            }
            if (!facts.errors) {
                if (evidence.header && !evidence.flags.incomplete) {
                    // The guard record also identifies a complete header with no flags.
                    header_record(data,"cpp-guard-v2",evidence.flags.guard);
                    for (const auto& flag:evidence.flags.names) header_record(data,"cpp-flag-v1",flag);
                    for (const auto& flag:evidence.flags.opaque) header_record(data,"cpp-opaque-v1",flag);
                }
                facts.modules=std::move(data.data);
                // Changing an intermediate include can hide or expose a base wrapper.
                if (language=="native-cpp" && std::any_of(includes.begin(),includes.end(),
                    [](const Include& include){ return !include.system; })) {
                    auto posting=std::lower_bound(facts.provides.begin(),facts.provides.end(),"cpp:hierarchy");
                    if (posting==facts.provides.end() || *posting!="cpp:hierarchy")
                        facts.provides.insert(posting,"cpp:hierarchy");
                }
            }
        } catch (const SourceFailure& error) {
            facts=error.rejected();
            if (!header_path(file.path) && !evidence.overflow && !evidence.required.empty() &&
                Text(error.what())=="CPP_ACTIVE_ERROR") {
                Writer probes;
                for (const auto& name:evidence.required) header_record(probes,"cpp-required-v1",name);
                for (const auto& inc:evidence.quoted)
                    header_record(probes,"cpp-watch-v1",inc.path,inc.line,inc.column);
                facts.modules+=probes.data;
            }
        } catch (const std::invalid_argument&) {
            facts={};
            facts.errors=1;
        }
    } else if (language=="native-typescript" || language=="native-javascript")
        facts=scan_script(file,config,methods,structure&CT_BLOCK_LAMBDAS,arrows);
    else if (language=="native-java") facts=scan_java(file,methods,true);
    else facts=scan_extra(file);
    if (!facts.errors && (language=="native-typescript" || language=="native-java"))
        scan_objects(file,facts,config,methods,arrows);
    if (!facts.errors && language=="native-java") module_facts(file,facts);
    if (!facts.errors && language=="native-python") {
        embedded::devices(file,facts);
        testing::python(file,facts);
    }
    if (!facts.errors && (language=="native-kicad" ||
        (!facts.hardware.empty() && (language=="native-c" || language=="native-cpp"))))
        embedded::net_keys(file,facts);

    generated::record(file,facts,origin);
    // The native preprocessor has already masked inactive C/C++ lines.
    bool native=language=="native-c" || language=="native-cpp";
    if (syntax && (!native || !facts.errors)) syntax->augment(file,facts.nodes);
    if (structure && !facts.errors) structure_tree(file,language,symbols,facts,structure);
    queries::append(file,language,facts);
    add_module(file,facts,false);
    return facts;
}

// Ordinary analysis never imports header flags. A rejected source may be
// replayed once after the pipeline has seen all incoming headers.
Facts semantic_scan(File& file,const Project& project,const std::vector<std::string>& defines,Syntax* syntax,
                    uint64_t key,uint32_t structure,bool inferredV) {
    return semantic_headers(file,project,defines,syntax,key,structure,inferredV,nullptr);
}
}
