#include "generated.hpp"
#include "symbols.hpp"
#include <filesystem>

namespace ct::generated {
namespace fs=std::filesystem;
namespace {
View filename(View path) { return path.substr(path.find_last_of("/\\")+1); }

// Generator paths can include an absolute build directory. Retain only a
// safe relative spelling or the leaf for unambiguous fallback.
std::string clean(View path) {
    if (path.empty() || path.size()>2048 || path.find_first_of("\r\n\"")!=View::npos) return {};
    if (path.front()=='/' || path.find_first_of(":\\")!=View::npos || path.find("../")!=View::npos)
        path=filename(path);
    return fs::path(path).lexically_normal().generic_string();
}

// A generator banner must precede code. Do not interpret a marker inside
// an ordinary string literal or in a later user comment as provenance.
std::string antlr(View body,bool python) {
    symbols::View prefix=python?"# Generated from ":"// Generated from ";
    for (unsigned i=0;i<24 && !body.empty();++i) {
        auto line=symbols::trim(body.substr(0,body.find('\n')));
        if (line.starts_with(prefix)) {
            line.remove_prefix(prefix.size());
            auto end=line.rfind(" by ANTLR ");
            if (end==View::npos || !line.substr(end+10).starts_with("4.")) return {};
            auto source=line.substr(0,end);
            return source.ends_with(".g4")?clean(source):std::string{};
        }
        if (!line.empty() && !line.starts_with(python?"#":"//")) break;
        auto end=body.find('\n');
        if (end==View::npos) break;
        body.remove_prefix(end+1);
    }
    return {};
}

// Bison emits table-driven parsers. Only its source map, not table labels,
// identifies a grammar. Conflicting source directives disable the link.
std::string bison(View body) {
    std::string found;
    while (!body.empty()) {
        auto end=body.find('\n');
        auto line=symbols::trim(body.substr(0,end));
        body.remove_prefix(end==View::npos?body.size():end+1);
        if (!line.starts_with("#line ")) continue;
        line=symbols::trim(line.substr(6));
        auto split=line.find_first_not_of("0123456789");
        if (!split || split==View::npos) continue;
        auto value=symbols::trim(line.substr(split));
        if (value.size()<3 || value.front()!='"' || value.back()!='"') continue;
        value=value.substr(1,value.size()-2);
        if (!grammar(value) || value.ends_with(".g4")) continue;
        auto candidate=clean(value);
        if (candidate.empty() || (!found.empty() && candidate!=found)) return {};
        found=std::move(candidate);
    }
    return found;
}
}

bool grammar(View path) {
    return path.ends_with(".g4") || path.ends_with(".y") || path.ends_with(".yy") || path.ends_with(".yacc");
}

std::string origin(const File& file,View language) {
    bool native=language=="native-cpp" || language=="native-c";
    if (!native && language!="native-java" && language!="native-python" && language!="native-csharp") return {};
    auto body=symbols::trim(file.text);
    if (body.starts_with("/* A Bison parser, made by GNU Bison ")) return bison(body);
    return antlr(body.substr(0,8192),language=="native-python");
}

// Use the same invalidation key for all contenders, including duplicates
// added in later revisions and a grammar received after its generated code.
void record(const File& file,Facts& facts,const std::string& source) {
    if (grammar(file.path))
        facts.provides.push_back("grammar-origin:"+std::string(filename(file.path)));
    if (source.empty() || facts.errors) return;
    facts.requires_keys.push_back("grammar-origin:"+std::string(filename(source)));
    Writer data;
    data.text("generated_from");
    data.text(source);
    data.number(1);
    data.number(1);
    facts.modules+=data.data;
}

void Index::add(View path,Id base,const Facts& facts) {
    if (!grammar(path) || facts.errors) return;
    Source data;
    for (Id i=0;i<facts.nodes.size();++i) {
        auto& n=facts.nodes[i];
        if (n.kind=="antlr-grammar" || n.kind=="bison-grammar") data.root=base+i;
        if (n.kind=="antlr-parser-rule") data.rules.emplace(n.name,base+i);
    }
    if (data.root==UINT32_MAX) return;
    auto it=sources.emplace(path,std::move(data)).first;
    auto [slot,first]=unique.emplace(filename(path),&it->second);
    if (!first) slot->second=nullptr;
}

// A sibling wins for bare names. An explicit relative source must match
// either the repository path or the path relative to the generated file.
const Index::Source* Index::resolve(View file,const std::string& name) const {
    auto sibling=(fs::path(file).parent_path()/name).generic_string();
    auto local=sources.find(sibling);
    if (name.find('/')!=std::string::npos) {
        auto exact=sources.find(name);
        if (exact!=sources.end()) {
            if (local!=sources.end() && exact!=local) return nullptr;
            return &exact->second;
        }
        return local==sources.end()?nullptr:&local->second;
    }
    if (local!=sources.end()) return &local->second;
    auto it=unique.find(name);
    return it==unique.end()?nullptr:it->second;
}

// Context accessors often have the exact same name as a production.
// Require the immediate declaring type to match the generated parser.
void Index::bind(View path,const std::string& source,const Facts& facts,Graph& graph) const {
    auto grammar=resolve(path,source);
    if (!grammar || facts.nodes.empty()) return;
    auto local=Id(facts.nodes.size()-1);
    graph.edges.push_back({local,grammar->root,{1,1,source,"generated_from"}});
    if (grammar->rules.empty()) return;
    auto stem=fs::path(path).stem().string();
    auto name=fs::path(source).stem().string();
    if (stem!=name+"Parser" && stem!=name) return;
    for (Id i=0;i<local;++i) {
        auto& node=facts.nodes[i];
        if (node.kind!="method" || node.provider.starts_with("user-")) continue;
        auto it=grammar->rules.find(node.name);
        if (it==grammar->rules.end()) continue;
        auto owner=stem+"."+node.name+"(";
        if (!node.signature.starts_with(owner) && node.signature.find("."+owner)==std::string::npos) continue;
        graph.edges.push_back({i,it->second,{node.line,node.column,node.name,"generated_from"}});
    }
}
}
