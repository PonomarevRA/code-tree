#pragma once
#include "embedded.hpp"
#include <unordered_set>

namespace ct::testing {
using namespace embedded;
void pytest(const File& file,Facts& facts);

// Inspect active tokens already validated by the respective language scanner.
// Track explicit imports so similarly named application attributes do not match.
class Markers {
    bool java;
    std::unordered_set<std::string> names;
    bool wildcard=false,params=false;
public:
    explicit Markers(bool jvm):java(jvm) {}
    void imported(Text name);
    Text classify(Text name) const;
};

// Accept a dotted identifier, including an optional wildcard import.
// Cap the spelling and never consume annotation arguments as a name.
template<class Tokens> std::string qualified(const Tokens& tokens,size_t at) {
    std::string result;
    while (at<tokens.size() && result.size()<128) {
        auto part=tokens[at].text;
        if (part.empty() || part.size()>64 || (part!="*" && !extra::initial(part.front()))) break;
        result+=part;
        if (++at>=tokens.size() || tokens[at].text!=".") break;
        result+='.';
        ++at;
    }
    return result;
}

// Only the adjacent declaration can own an annotation. Scope boundaries,
// fields and completed members all reset the pending marker.
template<class Tokens>
void annotations(const File& file,Facts& facts,const Tokens& tokens,bool java) {
    if (file.text.find(java?"junit":"Xunit")==Text::npos) return;
    Markers markers(java);
    Evidence out(file,facts);
    std::unordered_map<uint64_t,Id> methods;
    auto location=[](const auto& token){ return (uint64_t(token.line)<<32)|token.column; };
    for (Id id=0;id<facts.nodes.size();++id) {
        const auto& n=facts.nodes[id];
        if (n.kind=="method") methods.emplace(location(n),id);
    }
    Point site{};
    Text relation;
    std::string label;
    for (size_t i=0;i<tokens.size();++i) {
        const auto& token=tokens[i];
        auto text=token.text;
        if (text==(java?"import":"using")) markers.imported(qualified(tokens,i+1));
        if (text=="{" || text=="}" || text==";") relation={};
        if (text==(java?"@":"[")) {
            // A C# attribute list can mix multiple attributes. Only commas
            // outside argument lists start a new name.
            size_t end=i+2;
            if (!java && token.mate>i && token.mate<tokens.size()) end=token.mate;
            for (size_t j=i+1;j<end && j<tokens.size();++j) {
                if (j==i+1 || tokens[j-1].text==",") {
                    auto name=qualified(tokens,j);
                    auto kind=markers.classify(name);
                    if (!kind.empty()) {
                        site={tokens[j].line,tokens[j].column};
                        label=(java?"junit.":"xunit.")+name.substr(name.rfind('.')+1);
                        relation=kind;
                    }
                }
                if (tokens[j].mate>j && tokens[j].mate<end) j=tokens[j].mate;
            }
            if (!java && token.mate>i && token.mate<tokens.size()) i=token.mate;
            continue;
        }
        if (relation.empty()) continue;
        if (text=="(" && token.mate>i && token.mate<tokens.size()) {
            i=token.mate;
            continue;
        }
        auto hit=methods.find(location(token));
        if (hit==methods.end()) continue;
        out.link(module,hit->second,site,label,relation);
        relation={};
    }
    out.finish();
}
}
