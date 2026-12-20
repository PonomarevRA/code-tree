#include "profile_store.hpp"
#include <iomanip>
#include <ostream>
#include <limits>
#include <optional>
#include "profile/calibration.hpp"

namespace ct::profile {
namespace {
struct Counts {
    uint64_t support=0,conflicts=0;
    // Smoothed frequency of a matching observation under a uniform Beta
    // prior. This is structural support, not measured prediction accuracy.
    double confidence() const { return (support+1.0)/(support+double(conflicts)+2.0); }
};
using Rules=std::map<std::pair<Text,Text>,Counts>;
using Position=std::tuple<Text,Id,Id>;
using Key=std::tuple<Text,Id,Id,Text,Text,Id>;
struct Vertex {
    Text file;
    Declaration declaration;
    double confidence;
};
using Targets=std::vector<const Vertex*>;

// A language bucket never sees a known provider or another suffix. Index
// only declarations; the second pass streams call rows one file at a time.
class Group {
    std::map<Text,Text> files;
    Rules rules;
    const Calibration* calibration=nullptr;
    std::map<Position,Vertex> nodes;
    std::map<Key,Targets> index;
    std::map<const Vertex*,Targets> namedLoops;

    // A prototype with the same introducer supplies negative evidence for
    // a complete declaration, independently of the eventual body style.
    void contrast() {
        for (auto& [key,count]:rules) {
            if (key.first!="declaration") continue;
            auto prefix=key.second.substr(0,key.second.rfind(' '));
            auto it=rules.find({"prototype",prefix});
            if (it!=rules.end()) count.conflicts+=it->second.conflicts;
        }
    }

    // Top-level candidates have a file-local and a group-wide entry.
    // Nested declarations are visible only through their lexical parent.
    void declare(Text path,Declaration d) {
        auto it=rules.find({"declaration",d.rule});
        if (it==rules.end()) throw std::runtime_error("missing declaration evidence");
        auto counts=it->second;
        if (d.weak && (counts.support<2 || counts.support<=counts.conflicts)) return;
        if (d.parentLine && !nodes.contains({path,d.parentLine,d.parentColumn})) return;
        Position pos{path,d.line,d.column};
        auto [slot,ok]=nodes.emplace(pos,Vertex{path,std::move(d),counts.confidence()});
        if (!ok) throw std::runtime_error("duplicate profile declaration");
        auto& node=slot->second;
        auto& decl=node.declaration;
        // A named let binds its name only inside its body. Initializers and
        // following expressions are attributed to the enclosing caller.
        if (decl.rule=="(let name args)") {
            namedLoops[&node].push_back(&node);
            return;
        }
        index[{path,decl.parentLine,decl.parentColumn,decl.owner,decl.name,decl.arity}].push_back(&node);
        if (!decl.parentLine) index[{{},0,0,decl.owner,decl.name,decl.arity}].push_back(&node);
    }

    // An incompatible local arity still shadows an outer declaration.
    // Null means the name is absent. An empty set stops the outward search.
    const Targets* lookup(Text file,Id line,Id column,Text owner,const Call& call) const {
        static const Targets hidden;
        Key key{file,line,column,owner,call.name,0};
        auto it=index.lower_bound(key);
        if (it==index.end()) return nullptr;
        auto arity=std::get<5>(it->first);
        std::get<5>(key)=arity;
        if (it->first!=key) return nullptr;
        if (arity==call.arity) return &it->second;
        std::get<5>(key)=call.arity;
        it=index.find(key);
        return it==index.end() ? &hidden : &it->second;
    }

    // Search outward from the caller. An unresolved receiver cannot
    // fall back to a free function with a coincidentally matching name.
    const Targets* resolve(const Vertex& caller,const Call& call) const {
        Text file=caller.file,owner=call.type;
        if (!call.receiver.empty() && owner.empty()) return nullptr;
        if (call.receiver.empty()) {
            auto current=&caller;
            for (unsigned depth=0;depth<128;++depth) {
                auto& scope=current->declaration;
                if (auto found=lookup(file,scope.line,scope.column,scope.owner,call)) return found;
                if (scope.rule=="(let name args)" && scope.name==call.name)
                    return scope.arity==call.arity ? &namedLoops.at(current) : nullptr;
                if (!scope.parentLine) break;
                if (depth==127) return nullptr;
                current=&nodes.at({file,scope.parentLine,scope.parentColumn});
            }
            owner=caller.declaration.owner;
        }
        for (;;) {
            if (auto local=lookup(file,0,0,owner,call)) return local;
            if (auto global=lookup({},0,0,owner,call)) return global;
            if (call.style==firstArgumentStyle && call.arity!=UINT32_MAX) {
                // The scanner corroborated this exact signature locally.
                // Never retry a first-argument lookup in a sibling file.
                auto it=index.find({file,0,0,{},call.name,call.arity+1});
                return it!=index.end() && it->second.size()==1 ? &it->second : nullptr;
            }
            if (!call.receiver.empty() || owner.empty()) return nullptr;
            owner={};
        }
    }

    // Confidence is capped by the weakest prerequisite. Divide the mass
    // across equally admissible candidates before applying the UI filter.
    void links(Text file,const Call& c,double threshold,bool& first,std::ostream& out) const {
        auto from=nodes.find({file,c.callerLine,c.callerColumn});
        if (from==nodes.end()) return;
        auto targets=resolve(from->second,c);
        if (!targets || targets->empty() || targets->size()>32) return;
        auto support=std::min(from->second.confidence,rules.at({"call",c.style}).confidence());
        if (!c.receiver.empty()) support=std::min(support,rules.at({"type","receiver type"}).confidence());
        double weakest=support;
        for (auto node:*targets) weakest=std::min(weakest,node->confidence);
        for (auto node:*targets) {
            auto& d=node->declaration;
            double mass=std::min(support,node->confidence);
            double siteScore=weakest;
            if (node->file!=file) {
                mass*=0.75;
                siteScore*=0.75;
            }
            double weight=(calibration ? (*calibration)(siteScore,node->file!=file) : mass)/targets->size();
            if (weight<threshold) continue;
            if (!first) out<<',';
            first=false;
            out<<R"({"file":)"<<quote(file)<<R"(,"caller":)"<<quote(c.caller)
               <<R"(,"callerLine":)"<<c.callerLine<<R"(,"callerColumn":)"<<c.callerColumn
               <<R"(,"line":)"<<c.line<<R"(,"column":)"<<c.column<<R"(,"name":)"<<quote(c.name)
               <<R"(,"receiver":)"<<quote(c.receiver)<<R"(,"type":)"<<quote(c.type)
               <<R"(,"style":)"<<quote(c.style)<<R"(,"arity":)"<<d.arity
               <<R"(,"targetFile":)"<<quote(node->file)<<R"(,"targetLine":)"<<d.line
               <<R"(,"targetColumn":)"<<d.column<<R"(,"owner":)"<<quote(d.owner)
               <<R"(,"crossFile":)"<<(node->file!=file?"true":"false")
               <<R"(,"candidates":)"<<targets->size()<<R"(,"confidence":)"<<weight;
            if (calibration) out<<R"(,"structuralConfidence":)"<<mass/targets->size();
            out<<'}';
        }
    }

public:
    void file(Text path,Text row) { files.emplace(path,row); }
    void rule(Text kind,Text pattern,Counts count) { rules[{kind,pattern}]=count; }

    // Stream deterministic JSON without materializing a second edge graph.
    void emit(Text language,double threshold,std::ostream& out,const Calibration* fit) {
        calibration=fit;
        contrast();
        out<<R"({"language":)"<<quote(language)<<R"(,"files":)"<<files.size()<<R"(,"rules":[)";
        bool first=true;
        for (auto& [key,count]:rules) {
            if (key.first=="prototype") continue;
            // Keep singletons in per-file evidence for a future edit, but
            // surface only shapes corroborated by a second observation.
            if (key.first=="candidate" && count.support<2) continue;
            if (!first) out<<',';
            first=false;
            out<<R"({"kind":)"<<quote(key.first)<<R"(,"pattern":)"<<quote(key.second)
               <<R"(,"support":)"<<count.support<<R"(,"conflicts":)"<<count.conflicts
               <<R"(,"confidence":)"<<count.confidence()<<'}';
        }
        for (auto& [path,bytes]:files) {
            auto data=decode(bytes);
            for (auto& d:data.declarations) declare(path,std::move(d));
        }
        out<<R"(],"nodes":[)";
        first=true;
        for (auto& [_,node]:nodes) {
            auto& d=node.declaration;
            if (!first) out<<',';
            first=false;
            out<<R"({"file":)"<<quote(node.file)<<R"(,"name":)"<<quote(d.name)
               <<R"(,"owner":)"<<quote(d.owner)<<R"(,"rule":)"<<quote(d.rule)
               <<R"(,"line":)"<<d.line<<R"(,"column":)"<<d.column<<R"(,"arity":)"<<d.arity
               <<R"(,"weak":)"<<(d.weak?"true":"false")
               <<R"(,"parentLine":)"<<d.parentLine<<R"(,"parentColumn":)"<<d.parentColumn
               <<R"(,"confidence":)"<<node.confidence<<'}';
        }
        out<<R"(],"links":[)";
        first=true;
        for (auto& [path,bytes]:files) {
            auto data=decode(bytes);
            for (auto& c:data.calls) links(path,c,threshold,first,out);
        }
        out<<"]}";
    }
};
}

// Borrow all names from the mapped profile directory and its aggregate.
void render(const fs::path& folder,double threshold,std::ostream& out,const fs::path& calibration) {
    std::optional<Calibration> fit;
    if (!calibration.empty()) fit.emplace(calibration);
    Spool spool;
    load(folder,Snapshot(folder),spool);
    std::map<std::string,Group> groups;
    for (auto& [path,row]:spool.profiles) groups[language(path)].file(path,row.prior);
    for (auto& [key,count]:spool.ruleCounts) {
        auto& [group,kind,pattern]=key;
        groups.at(group).rule(kind,pattern,{count.first,count.second});
    }
    auto saved=out.precision();
    out<<std::setprecision(std::numeric_limits<double>::max_digits10)<<R"({"version":1,"model":"structural-beta-v1",)";
    if (fit) out<<R"("linkCalibration":)"<<quote(fit->model())<<',';
    out<<R"("profiles":[)";
    while (!groups.empty()) {
        auto it=groups.begin();
        it->second.emit(it->first,threshold,out,fit ? &*fit : nullptr);
        groups.erase(it);
        if (!groups.empty()) out<<',';
    }
    out<<"]}\n";
    out.precision(saved);
}
}
