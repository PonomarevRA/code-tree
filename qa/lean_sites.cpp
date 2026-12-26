// Compare two verified Lean snapshots of identical source files in the same
// order. Node ids and declaration order may change when a macro is recognized.
#include "snapshot.hpp"
#include <algorithm>
#include <iostream>
#include <map>
#include <tuple>

namespace {
using ct::Id;
using ct::Text;
using Key=std::tuple<Id,Id,Text,Id,Id,Text>;
struct Site {
    Key key;
    Text status;
    Id target;
};

// Keep library targets but never count their own references as Riemann sites.
bool library(Text file) {
    Text root=file.substr(0,file.find_first_of("/."));
    return root=="Mathlib" || root=="Init" || root=="Std" || root=="Lean" || root=="Batteries";
}

struct Cursor {
    ct::Snapshot graph;
    struct Location { Id file,line,column,name,kind; };
    std::vector<Location> nodes;
    std::vector<Site> sites;
    Id offset=0;

    // Cache compact offsets once instead of decompressing random target pages.
    explicit Cursor(const char* path):graph(path) {
        nodes.reserve(graph.size());
        for (Id i=0;i<graph.size();++i) {
            auto v=graph.node(i);
            nodes.push_back({v.file,v.line,v.column,v.name,v.kind});
        }
    }

    // Only one file's references need sorting. Include every original miss,
    // including an import if the graph has one. Never count containment.
    Text read(bool libraries,bool owner) {
        sites.clear();
        while (offset<nodes.size()) {
            Text file=graph.text(nodes[offset].file);
            bool skip=library(file)!=libraries;
            while (offset<nodes.size() && graph.text(nodes[offset].file)==file) {
                auto id=offset++;
                if (skip) continue;
                auto v=graph.node(id);
                for (Id i=0;i<v.count;++i) {
                    auto c=graph.call(v.first+i);
                    auto reason=graph.text(c.reason);
                    Text status="bound";
                    if (c.target==ct::unknown) status=reason=="ambiguous"?"ambiguous":"missing";
                    else if (reason!="uses" && reason!="includes") continue;
                    // An alias can repeat a use for several owners at the
                    // same token. Disambiguate those library sites by owner.
                    Key key{c.line,c.column,graph.text(c.name),0,0,{}};
                    if (owner) key={c.line,c.column,graph.text(c.name),v.line,v.column,graph.text(v.name)};
                    sites.push_back({key,status,c.target});
                }
            }
            if (skip) continue;
            std::sort(sites.begin(),sites.end(),[](const Site& a,const Site& b) {return a.key<b.key;});
            for (size_t i=1;i<sites.size();++i)
                if (sites[i-1].key==sites[i].key) throw std::runtime_error("duplicate source coordinate");
            return file;
        }
        return {};
    }

    // Names distinguish two generated spellings anchored at the same attribute.
    auto target(Id id) const {
        const auto& v=nodes.at(id);
        return std::tuple{graph.text(v.file),v.line,v.column,graph.text(v.name)};
    }
};

struct Counts {
    std::map<std::pair<Text,Text>,size_t> matrix;
    size_t changed=0,files=0;
    bool details;

    // Merge by source coordinate and spelling even if the owner has changed.
    void compare(Text file,const Cursor& before,const Cursor& after) {
        ++files;
        size_t i=0,j=0;
        while (i<before.sites.size() || j<after.sites.size()) {
            auto a=i<before.sites.size()?&before.sites[i]:nullptr;
            auto b=j<after.sites.size()?&after.sites[j]:nullptr;
            if (a && b && a->key!=b->key) {
                if (a->key<b->key) b=nullptr;
                else a=nullptr;
            }
            Text from=a?a->status:"absent",to=b?b->status:"absent";
            ++matrix[{from,to}];
            bool different=from!=to;
            if (from=="bound" && to=="bound" && before.target(a->target)!=after.target(b->target)) {
                ++changed;
                different=true;
            }
            if (details && different) {
                auto [line,col,name,owner_line,owner_col,owner_name]=(a?a:b)->key;
                std::cout<<from<<'\t'<<to<<'\t'<<name<<'\t'<<file<<':'<<line<<':'<<col;
                if (from=="bound") std::cout<<'\t'<<before.graph.key(a->target);
                if (to=="bound") std::cout<<'\t'<<after.graph.key(b->target)
                    <<'\t'<<after.graph.text(after.nodes[b->target].kind);
                std::cout<<'\n';
            }
            if (a) ++i;
            if (b) ++j;
        }
    }
};
}

// Summary goes to stderr. Optional TSV details on stdout support source audits.
int main(int argc,char** argv) {
    if (argc<3) return 2;
    bool details=false,strict=false,libraries=false,owner=false;
    for (int i=3;i<argc;++i) {
        if (Text(argv[i])=="--details") details=true;
        else if (Text(argv[i])=="--require-preserved") strict=true;
        else if (Text(argv[i])=="--libraries") libraries=true;
        else if (Text(argv[i])=="--owners") owner=true;
        else return 2;
    }
    std::ios::sync_with_stdio(false);
    Cursor before(argv[1]),after(argv[2]);
    Counts counts{};
    counts.details=details;
    for (;;) {
        auto file=before.read(libraries,owner || libraries);
        if (file!=after.read(libraries,owner || libraries)) throw std::runtime_error("different file sets or order");
        if (file.empty()) break;
        counts.compare(file,before,after);
    }
    std::cerr<<"files "<<counts.files<<"\nretargeted "<<counts.changed<<'\n';
    for (auto& [states,count]:counts.matrix)
        std::cerr<<states.first<<' '<<states.second<<' '<<count<<'\n';
    // A lower unresolved count can hide deletions or changes of destination.
    if (strict) {
        if (!counts.files || counts.changed || !counts.matrix.contains({"bound","bound"})) return 1;
        for (auto& [states,count]:counts.matrix)
            if (count && states.first=="bound" && states.second!="bound") return 1;
    }
}
