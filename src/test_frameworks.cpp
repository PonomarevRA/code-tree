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

// Track module-level bindings in execution order. Only an explicit unittest
// import can prove a base. Arbitrary TestCase names and computed bases abstain.
class UnitTestBases {
    std::unordered_set<Text> modules,bases;
    Text active;

    void forget(Text name) {
        modules.erase(name);
        bases.erase(name);
    }

    // Accept bare and qualified aliases, including parenthesized import lists.
    void imports(py::Tokens line,bool from) {
        size_t i=1;
        bool standard=false;
        if (from) {
            while (i<line.size() && line[i].text!="import") ++i;
            standard=(i==2 && line[1].text=="unittest") ||
                     (i==4 && line[1].text=="unittest" && line[2].text=="." && line[3].text=="case");
            ++i;
        }
        while (i<line.size()) {
            auto name=line[i++].text;
            if (name=="(" || name=="," || name==")") continue;
            if (name=="*") { modules.clear(); bases.clear(); return; }
            auto start=i;
            while (i+1<line.size() && line[i].text==".") i+=2;
            bool standardModule=i==start || (i==start+2 && line[start+1].text=="case");
            auto bound=name;
            if (i+1<line.size() && line[i].text=="as") { bound=line[i+1].text; i+=2; }
            forget(bound);
            if (!from && standardModule && name=="unittest") modules.insert(bound);
            if (from && standard && name=="TestCase") bases.insert(bound);
        }
    }

    bool testBase(py::Tokens line) const {
        if (line.size()<5 || line[2].text!="(") return false;
        for (size_t i=3;i+1<line.size();++i) {
            if (line[i].depth!=1 || (i>3 && line[i-1].text!=",")) continue;
            size_t end=i+1;
            if (modules.contains(line[i].text) && i+3<line.size() &&
                line[i+1].text=="." && line[i+2].text=="TestCase") end=i+3;
            else if (!bases.contains(line[i].text)) continue;
            if (line[end].text=="," || line[end].text==")") return true;
        }
        return false;
    }

    // A target list can bind several names and chained assignment has multiple
    // target lists. Do not interpret an attribute or a subscript as a name binding.
    void targets(py::Tokens line) {
        for (size_t i=0;i<line.size();++i) {
            if (line[i].text==":") break;
            if (!line[i].word || (i && line[i-1].text==".")) continue;
            if (i+1<line.size() && (line[i+1].text=="." || line[i+1].text=="[")) continue;
            forget(line[i].text);
        }
    }

    void statement(py::Tokens line) {
        auto first=line.front().text;
        if (first=="import" || first=="from") return imports(line,first=="from");
        if (first=="class" && testBase(line)) active=line[1].text;
        if ((first=="class" || first=="def") && line.size()>1) return forget(line[1].text);
        if (first=="async" && line.size()>2 && line[1].text=="def") return forget(line[2].text);
        if (first=="del") return targets(line.subspan(1));
        size_t start=0;
        for (size_t i=0;i<line.size();++i) {
            if (line[i].depth || line[i].text!="=") continue;
            targets(line.subspan(start,i-start));
            start=i+1;
        }
    }

public:
    // A later module-level statement closes the class, including a redefinition.
    void observe(py::Tokens line) {
        active={};
        size_t start=0;
        for (size_t i=0;i<=line.size();++i) {
            if (i!=line.size() && (line[i].depth || line[i].text!=";")) continue;
            if (i>start) statement(line.subspan(start,i-start));
            start=i+1;
        }
    }

    bool matches(const Node& node,Text owner) const {
        return !active.empty() && owner==active && node.kind=="method" && node.name.starts_with("test");
    }
};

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
void python(const File& file,Facts& facts) {
    bool discover=test_path(file.path);
    bool decorators=file.text.find("pytest")!=Text::npos;
    bool unittest=file.text.find("unittest")!=Text::npos;
    if (!discover && !decorators && !unittest) return;
    UnitTestBases bases;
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
            if (unittest && !pass && !indent) bases.observe(line);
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
            } else if (unittest && bases.matches(node,owner)) {
                // unittest methods are not pytest fixture consumers.
                out.link(module,id,{node.line,node.column},"unittest.TestCase","test_case");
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
