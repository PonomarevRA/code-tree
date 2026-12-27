#pragma once
#include "facts.hpp"
#include "projects.hpp"
#include "preprocess.hpp"
#include <map>
#include <set>
#include <unordered_map>
namespace ct {
// Each project is interpreted in its own directory. An explicit source entry
// wins over proximity. Conflicting peers cannot provide a unique context.
class Context {
    std::map<std::string,Project,std::less<>> projects;
    using Entry=std::pair<std::string_view,const Project*>;
    using Lookup=std::unordered_multimap<std::string_view,Entry>;
    mutable Lookup directories,members;
    mutable bool indexed=false;
    struct Match { const Project* project=nullptr; bool ambiguous=false; };
    Match match(std::string_view path) const;
    void reset_index();
    void build_index() const;
    void extend(const Project& root,Project& result,std::set<const Project*>& visited) const;
public:
    void restore(const std::string& path,std::string_view encoded);
    void remove(const std::string& path) { reset_index(); projects.erase(path); }
    // Project edges use explicit normalized paths. A source-only delta
    // cannot change a different project's references or source list.
    template<class Paths> bool affected(std::string_view path,const Paths& paths) const {
        auto it=projects.find(path);
        if (it==projects.end()) return true;
        for (auto& source:it->second.sources)
            if (paths.contains(source)) return true;
        for (auto& ref:it->second.references)
            if (paths.contains(ref)) return true;
        return false;
    }
    Project select(std::string_view path) const;
    AssemblyScope assembly_scope(std::string_view path) const;
    std::string insert(const File& file);
};

struct Syntax;
void add_module(const File& file,Facts& facts,bool project);
Facts semantic_scan(File& file,const Project& config,const std::vector<std::string>& defines,Syntax* syntax,uint64_t settings,uint32_t structure=0,bool inferredV=false);
struct ScriptArrows;
Facts scan_script(const File& file,const Project& project,Methods* methods,bool outline,ScriptArrows& arrows);
Facts scan_contextual(const File& file,const Project& project,const std::vector<Alias>& aliases,Methods* methods=nullptr,
                      const std::vector<Include>& includes={},const std::vector<MacroSignature>& macros={});
std::unique_ptr<Resolver> module_resolver(const Context& context);
Project project_data(std::string_view encoded);
void module_facts(const File& file,Facts& facts);
}
