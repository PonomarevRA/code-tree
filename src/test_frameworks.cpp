#include "test_frameworks.hpp"
#include "python_lexer.hpp"
#include <filesystem>

namespace ct::testing {
namespace {
// Framework packages are matched literally, independent of user classes.
bool junit_package(Text package) {
    return package=="org.junit" || package=="org.junit.jupiter.api" ||
           package=="org.junit.jupiter.params";
}

bool test_path(Text path) {
    auto name=std::filesystem::path(path).filename().string();
    return name.starts_with("test_") || name.ends_with("_test.py");
}

// Only top-level functions and direct methods of Test* classes participate.
// A same-name nested helper must not acquire a module-level test marker.
bool collected(const Node& n) {
    if (!n.name.starts_with("test")) return false;
    auto dot=n.signature.find('.');
    if (n.kind=="function") return dot==Text::npos;
    return n.kind=="method" && n.signature.starts_with("Test") && dot!=Text::npos &&
           n.signature.find('.',dot+1)==Text::npos;
}

using Fixtures=std::unordered_map<Text,Id>;
using Scopes=std::unordered_map<Text,Fixtures>;

// Retain literal fixture aliases only for matching in this pass.
Text alias(py::Tokens line) {
    for (size_t i=0;i+2<line.size();++i) {
        if (line[i].depth!=1 || line[i].text!="name" || line[i+1].text!="=") continue;
        auto s=line[i+2].text;
        if (s.size()<3 || s.size()>130 || (s.front()!='"' && s.front()!='\'') ||
            s.front()!=s.back()) return {};
        s=s.substr(1,s.size()-2);
        for (auto c:s) if (!py::part(c)) return {};
        return s;
    }
    return "default:";
}

// Prefer a class fixture over a module fixture. Preserve ambiguity.
Id resolve(const Scopes& scopes,Text owner,Text name) {
    for (Text key:{owner,Text{}}) {
        auto scope=scopes.find(key);
        if (scope==scopes.end()) continue;
        auto it=scope->second.find(name);
        if (it!=scope->second.end()) return it->second;
    }
    return module;
}

// Record parameter names only. Annotations, default values and variadic
// arguments are not by themselves evidence of a fixture dependency.
void arguments(py::Tokens ts,size_t open,Id id,const Scopes& fixtures,Text owner,Evidence& out) {
    if (open>=ts.size() || ts[open].text!="(") return;
    size_t start=open+1;
    bool optional=false;
    for (size_t i=start;i<ts.size();++i) {
        if (ts[i].depth>1) continue;
        if (ts[i].text=="=") optional=true;
        if (ts[i].depth && ts[i].text!=",") continue;
        if (!optional && start<i && ts[start].word && ts[start].text!="self" && ts[start].text!="cls") {
            auto& arg=ts[start];
            auto found=resolve(fixtures,owner,arg.text);
            if (found!=module && found!=id)
                out.link(id,found,{arg.line,arg.column},arg.text,"uses_fixture");
        }
        if (!ts[i].depth) break;
        start=i+1;
        optional=false;
    }
}
}

void Markers::imported(Text name) {
    if (!java) {
        if (name=="Xunit") wildcard=true;
        return;
    }
    auto dot=name.rfind('.');
    if (dot==Text::npos || !junit_package(name.substr(0,dot))) return;
    if (name=="org.junit.jupiter.params.*") params=true;
    else if (name.substr(dot+1)=="*") wildcard=true;
    else names.emplace(name.substr(dot+1));
}

Text Markers::classify(Text name) const {
    auto dot=name.rfind('.');
    if (dot!=Text::npos) {
        auto package=name.substr(0,dot);
        if (java ? !junit_package(package) : package!="Xunit") return {};
        name.remove_prefix(dot+1);
    } else {
        bool allowed=name=="ParameterizedTest"?params:wildcard;
        if (!allowed && !names.contains(std::string(name))) return {};
    }
    if (!java) {
        if (name=="Fact" || name=="Theory" || name=="FactAttribute" || name=="TheoryAttribute")
            return "test_case";
        return {};
    }
    for (Text marker:{"Test","TestFactory","TestTemplate","ParameterizedTest","RepeatedTest"})
        if (marker==name) return "test_case";
    for (Text marker:{"Before","After","BeforeClass","AfterClass","BeforeAll","BeforeEach","AfterAll","AfterEach"})
        if (marker==name) return "test_hook";
    return {};
}

// Two statement-wise passes let a test request a fixture declared later
// without retaining bodies, parameter lists or decorator arguments.
void pytest(const File& file,Facts& facts) {
    bool discover=test_path(file.path);
    bool decorators=file.text.find("pytest")!=Text::npos;
    if (!discover && !decorators) return;
    std::unordered_map<uint64_t,Id> ids;
    auto location=[](const auto& n){ return (uint64_t(n.line)<<32)|n.column; };
    for (Id id=0;id<facts.nodes.size();++id) {
        const auto& n=facts.nodes[id];
        if (n.kind=="method" || n.kind=="function") ids.emplace(location(n),id);
    }
    Evidence out(file,facts);
    Scopes fixtures;
    std::unordered_set<Id> cases;
    for (int pass=0;pass<2;++pass) {
        if (pass && (fixtures.empty() || cases.empty())) break;
        py::Lexer lexer(file.text);
        std::vector<py::Token> line;
        Id indent;
        bool imported=false,direct=false,fixture=false,parameters=false;
        Text fixtureName;
        while (lexer.next(line,indent)) {
            if (line.empty()) continue;
            auto at=[&](size_t i){ return i<line.size()?line[i].text:Text{}; };
            if (!indent && at(0)=="import" && at(1)=="pytest" && at(2)!="as") imported=true;
            if (!indent && at(0)=="from" && at(1)=="pytest" && at(2)=="import" && at(3)=="fixture") direct=true;
            if (at(0)=="@") {
                if ((direct && at(1)=="fixture") ||
                    (imported && at(1)=="pytest" && at(2)=="." && at(3)=="fixture")) {
                    fixture=true;
                    fixtureName=alias(line);
                }
                if (at(1)=="pytest" && at(3)=="mark" && at(5)=="parametrize") parameters=true;
                continue;
            }
            bool isFixture=fixture;
            bool parametrized=parameters;
            parameters=fixture=false;
            size_t def=at(0)=="async"?1:0;
            if (at(def)!="def" || def+1>=line.size()) continue;
            auto match=ids.find(location(line[def+1]));
            if (match==ids.end()) continue;
            Id id=match->second;
            const auto& node=facts.nodes[id];
            auto dot=node.signature.rfind('.');
            Text owner;
            if (dot!=Text::npos) owner=Text(node.signature).substr(0,dot);
            if (pass) {
                // Parametrization may supply values that shadow fixtures.
                if (cases.contains(id) && !parametrized) arguments(line,def+2,id,fixtures,owner,out);
            } else if (isFixture && (!indent || node.kind=="method")) {
                if (fixtureName=="default:") fixtureName=node.name;
                if (!fixtureName.empty()) {
                    auto [it,unique]=fixtures[owner].emplace(fixtureName,id);
                    if (!unique) it->second=module;
                }
                out.link(module,id,{node.line,node.column},"pytest.fixture","test_fixture");
                cases.insert(id);
            } else if (!isFixture && discover && collected(node)) {
                out.link(module,id,{node.line,node.column},"pytest","test_case");
                cases.insert(id);
            }
        }
    }
    out.finish();
}
}
