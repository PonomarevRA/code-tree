#include "generated.hpp"
#include "context.hpp"
#include "embedded.hpp"
#include "extra_lexer.hpp"
#include "stream.hpp"
#include "wire.hpp"
#include <unordered_map>
#include <unordered_set>

namespace ct {
// Package-qualified Java imports can identify a compilation unit without
// assuming its source tree matches the package hierarchy.
void module_facts(const File& file,Facts& facts) {
    auto tokens=extra::Lexer(file.text,extra::Language::java).run();
    Writer out;
    for (size_t i=0;i<tokens.size();++i) {
        auto& t=tokens[i];
        if (t.text=="{") break;
        if (t.text!="import" && t.text!="package") continue;
        bool package=t.text=="package";
        ++i;
        bool member=i<tokens.size() && tokens[i].text=="static";
        if (member) ++i;
        std::string path;
        while (i<tokens.size() && tokens[i].text!=";") {
            if (path.size()>4096 || tokens[i].literal) return;
            path+=tokens[i++].text;
        }
        if (path.empty() || path.ends_with(".*")) continue;
        if (member && path.find('.')!=Text::npos) path.resize(path.rfind('.'));
        out.text(package?"package":"java");
        out.text(path);
        out.number(t.line);
        out.number(t.column);
    }
    facts.modules=std::move(out.data);
}

namespace {
using Paths=std::unordered_map<std::string,Id>;

// Multiple modules claiming one spelling indicate an ambiguous source set.
void claim(Paths& index,const std::string& name,Id id) {
    auto [it,inserted]=index.emplace(name,id);
    if (!inserted && it->second!=id) it->second=unknown;
}

Id lookup(const Paths& index,const std::string& name) {
    auto it=index.find(name);
    return it==index.end()?unknown:it->second;
}

// A module node is the last local node. All path resolution stays within
// the delivered file set. Filesystem lookups would break streamed updates.
class Modules final : public Resolver {
    const Context& context;
    generated::Index grammars;
    Paths files,imports,java,native;
    struct Function { Id id,min,max; };
    using Members=std::unordered_multimap<std::string,Function>;
    std::unordered_map<Id,Members> headers;

    // Header-local free functions may be visible across an active include.
    // Exclude class members and unqualified guesses about external libraries.
    void header(Text path,Id base,Id module,const Facts& facts) {
        Reader data{facts.declarations};
        std::string prefix="native-cpp:"+std::string(path)+":";
        while (!data.empty()) {
            Id local=data.number();
            Text key=data.text();
            if (local==unknown) { data.text(); continue; }
            Id lo=data.number(),hi=data.number();
            if (local>=facts.nodes.size() || !key.starts_with(prefix)) continue;
            auto& fn=facts.nodes[local];
            if (key.substr(prefix.size())==fn.name && fn.kind=="function")
                headers[module].emplace(fn.name,Function{base+local,lo,hi});
        }
    }

    // One included declaration wins over a global C spelling. Multiple
    // candidates remain ambiguous. Never override a definition in this file.
    Id select(const std::set<Id>& includes,const std::string& name,Id arity,
              bool& ambiguous,size_t& budget) const {
        Id found=unknown;
        auto spend=[&] {
            if (budget) --budget;
            else ambiguous=true;
            return !ambiguous;
        };
        for (auto module:includes) {
            if (!spend()) return unknown;
            auto it=headers.find(module);
            if (it==headers.end()) continue;
            auto [first,last]=it->second.equal_range(name);
            for (;first!=last;++first) {
                if (!spend()) return unknown;
                auto& f=first->second;
                if (arity<f.min || arity>f.max) continue;
                if (found!=unknown) { ambiguous=true; return unknown; }
                found=f.id;
            }
        }
        return found;
    }

    // Track original edge positions by source location. Store indices so
    // appending newly resolved sites cannot invalidate the lookup table.
    void resolve_headers(const Facts& facts,const std::set<Id>& includes,Id base,Graph& graph) const {
        std::unordered_map<uint64_t,size_t> external;
        auto key=[](Id line,Id col) { return (uint64_t(line)<<32)|col; };
        for (size_t i=0;i<graph.edges.size();++i) {
            auto& e=graph.edges[i];
            if (e.site.reason=="lexical-candidate" && (e.target<base || e.target>=base+facts.nodes.size()))
                external[key(e.site.line,e.site.column)]=i;
        }
        Reader data{facts.references};
        std::vector<size_t> cursor(graph.nodes.size());
        size_t budget=2000000;
        while (!data.empty()) {
            auto caller=data.number(),line=data.number(),column=data.number();
            auto name=data.text(),symbol=data.text();
            Id arity=data.number();
            bool bare=symbol.starts_with("cpp:bare:") || symbol.starts_with("cpp:this:");
            if (!bare && !symbol.starts_with("native-cpp:") && !symbol.starts_with("sketch:") &&
                !symbol.starts_with("c:extern:")) continue;
            auto& sites=graph.nodes.at(caller).unresolved;
            auto& j=cursor[caller];
            while (j<sites.size() && std::tie(sites[j].line,sites[j].column)<std::tie(line,column)) ++j;
            bool pending=j<sites.size() && sites[j].line==line && sites[j].column==column;
            // A nested namespace reaches global helpers only after lexical lookup
            // found no declaration. Never replace an existing namespace target.
            if (bare && (!pending || sites[j].reason!="header-pending")) continue;
            auto current=external.find(key(line,column));
            if (!pending && current==external.end()) continue;
            bool ambiguous=false;
            Id target=select(includes,std::string(name),arity,ambiguous,budget);
            if (current!=external.end()) {
                auto& edge=graph.edges[current->second];
                if (ambiguous) {
                    edge.target=unknown;
                    auto site=edge.site;
                    site.reason="ambiguous";
                    sites.push_back(std::move(site));
                } else if (target!=unknown) edge.target=target;
            } else if (target!=unknown && (symbol.starts_with("c:extern:") || sites[j].reason!="ambiguous")) {
                sites[j].reason="lexical-candidate";
                graph.edges.push_back({caller,target,sites[j]});
                sites[j++].line=0;
            }
        }
        std::erase_if(graph.edges,[](const Edge& edge){return edge.target==unknown;});
    }

    // Search the including directory before configured include roots for
    // quotes. Angle brackets do not authorize a search of the host SDK.
    Id include(Text path,const std::string& name,bool system,const Project& config) const {
        if (name.empty() || name.starts_with('/') || name.find(':')!=std::string::npos) return unknown;
        auto find=[&](const fs::path& dir) {
            auto candidate=(dir/name).lexically_normal().generic_string();
            return lookup(native,candidate);
        };
        if (!system) {
            auto local=find(fs::path(path).parent_path());
            if (local!=unknown) return local;
        }
        for (auto& dir:config.includes) {
            auto id=find(dir);
            if (id!=unknown) return id;
        }
        return unknown;
    }
public:
    explicit Modules(const Context& settings):context(settings) {}

    // Index file IDs before binding any dependencies, including forward imports.
    void add(Text path,Id base,const Facts& facts) override {
        if (facts.nodes.empty()) return;
        Id module=base+Id(facts.nodes.size()-1);
        grammars.add(path,base,facts);
        claim(files,std::string(path),module);
        auto language=provider(path);
        if (language=="native-c" || language=="native-cpp") claim(native,std::string(path),module);
        if (language=="native-typescript" || language=="native-javascript")
            claim(imports,std::string(path.substr(0,path.rfind('.'))),module);
        if (path.ends_with(".h") || path.ends_with(".hpp") || path.ends_with(".hh") || path.ends_with(".hxx"))
            header(path,base,module,facts);
        if (language=="native-java") {
            Reader data{facts.modules};
            std::string prefix;
            if (!data.empty() && data.text()=="package") prefix=std::string(data.text())+".";
            claim(java,prefix+fs::path(path).stem().string(),module);
        }
    }

    // Module relations never enter the function symbol table.
    void bind(Text path,Id base,const Facts& facts,Graph& graph) const override {
        if (facts.nodes.empty()) return;
        Id local=Id(facts.nodes.size()-1);
        // Syntax additions form a contiguous suffix before the module anchor.
        for (Id i=local;i>0;--i) {
            const auto& n=facts.nodes[i-1];
            if (n.provider=="native-structure" || n.provider.starts_with("user-") || n.kind.starts_with("embedded:")) continue;
            if (n.provider!="tree-sitter") break;
            graph.edges.push_back({local,base+i-1,{n.line,n.column,n.name,"contains"}});
        }
        if (!facts.hardware.empty()) embedded::bind(facts,base,graph);
        if (facts.modules.empty()) return;
        if (facts.nodes.back().kind=="project") {
            auto project=project_data(facts.modules);
            auto connect=[&](const std::string& name,const char* relation) {
                auto id=lookup(files,name);
                if (id!=unknown) graph.edges.push_back({local,id,{1,1,name,relation}});
            };
            for (auto& ref:project.references) connect(ref,"depends_on");
            for (auto& file:project.sources) connect(file,"contains");
            return;
        }
        Reader data{facts.modules};
        std::set<Id> includes;
        auto config=context.select(path);
        while (!data.empty()) {
            auto kind=data.text();
            std::string name(data.text());
            Id line=data.number(),column=data.number();
            if (kind=="generated_from") {
                grammars.bind(path,name,facts,graph);
                continue;
            }
            if (kind=="package") continue;
            bool header=kind=="includes" || kind=="system";
            Id target=unknown;
            if (header) target=include(path,name,kind=="system",config);
            else if (kind=="java") target=lookup(java,name);
            else if (kind=="imports") {
                target=lookup(imports,name);
                if (!imports.contains(name)) target=lookup(imports,name+"/index");
            }
            if (target==unknown) continue;
            if (header) includes.insert(target);
            graph.edges.push_back({local,target,{line,column,name,header?"includes":"imports"}});
        }
        if (!includes.empty()) resolve_headers(facts,includes,base,graph);
        // Even when every include is missing, consume the lexical pass marker
        // before publishing diagnostics in the public graph.
        if (includes.empty() && provider(path)!="native-cpp") return;
        for (auto& node:graph.nodes) {
            for (auto& site:node.unresolved)
                if (site.reason=="header-pending") site.reason="unresolved";
            std::erase_if(node.unresolved,[](const Site& s){return s.line==0;});
        }
    }
};
}
std::unique_ptr<Resolver> module_resolver(const Context& context) { return std::make_unique<Modules>(context); }
}
