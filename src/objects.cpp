#include "objects_scan.hpp"
#include <algorithm>
#include <array>
#include <map>

namespace ct::objects {
struct Base {
    String key;
    Site site;
    Id target=missing;
};
struct Member {
    Id id,owner,flags,low,high;
};
struct Type {
    String key;
    Id flags;
    std::vector<Base> bases;
    std::vector<Id> children;
    std::unordered_map<String,std::vector<Member>> members;
};

// The add pass retains type and method declarations only. Class hierarchy
// edges are resolved after all aliases are available, before the first bind.
class Indexer final : public Resolver {
    static constexpr size_t hierarchy_limit=96;
    static constexpr size_t ts_dispatch_types=256;
    static constexpr size_t ts_dispatch_targets=64;
    static constexpr size_t ts_dispatch_cache_entries=1024;
    using DispatchKey=std::array<Id,4>;
    std::unordered_map<String,Id> keys;
    std::unordered_map<String,String> aliases;
    std::unordered_map<Id,String> returns;
    mutable std::unordered_map<Id,Type> types;
    mutable std::map<DispatchKey,std::vector<Id>> ts_dispatch_cache;
    mutable bool ready=false;

    // Resolve a finite chain of explicit exports. A duplicate declaration or
    // conflicting barrel export has no preferred target, even if added first.
    Id resolve(const String& key) const {
        auto current=&key;
        for (int depth=0;depth<24 && !current->empty();++depth) {
            if (auto entry=keys.find(*current);entry!=keys.end()) return entry->second;
            auto redirect=aliases.find(*current);
            if (redirect==aliases.end()) break;
            current=&redirect->second;
        }
        return missing;
    }

    static bool same_package(const Type& a,const Type& b) {
        if (!a.key.starts_with("J:") || !b.key.starts_with("J:")) return false;
        return View(a.key).substr(0,a.key.rfind('.')+1)==View(b.key).substr(0,b.key.rfind('.')+1);
    }

    // Collect distinct reachable types up to a hard limit. Reject rather than
    // choosing an arbitrary prefix of a wide hierarchy. Visited IDs stop cycles.
    bool walk(Id root,bool down,std::vector<Id>& result,size_t limit=hierarchy_limit) const {
        result.push_back(root);
        std::unordered_set<Id> visited{root};
        for (Index i=0;i<result.size();++i) {
            const auto& t=types.at(result[i]);
            if (down) {
                if (t.children.size()>limit) return false;
                for (Id next:t.children)
                    if (visited.insert(next).second) result.push_back(next);
            } else {
                if (t.bases.size()>limit) return false;
                for (const auto& edge:t.bases)
                    if (edge.target!=missing && visited.insert(edge.target).second) result.push_back(edge.target);
            }
            if (result.size()>limit) return false;
        }
        return true;
    }

    // Link exact, visible class and interface declarations. Drop cyclic
    // inheritance as a group, so declaration order cannot repair a broken cycle.
    void link() const {
        for (auto& [id,t]:types) {
            if (resolve(t.key)!=id) continue;
            for (auto& ref:t.bases) {
                auto target=resolve(ref.key);
                if (target==missing || target==id) continue;
                const auto& base=types.at(target);
                if ((base.flags&internal) && !same_package(t,base)) continue;
                bool expect_interface=ref.site.reason=="implements" || (t.flags&contract);
                if ((base.flags&sealed) || bool(base.flags&contract)!=expect_interface) continue;
                ref.target=target;
            }
        }
        std::vector<Base*> invalid;
        for (auto& [id,t]:types) {
            for (auto& ref:t.bases) {
                if (ref.target==missing) continue;
                std::vector<Id> ancestors;
                if (!walk(ref.target,false,ancestors) ||
                    std::find(ancestors.begin(),ancestors.end(),id)!=ancestors.end()) invalid.push_back(&ref);
            }
        }
        for (auto ref:invalid) ref->target=missing;
        for (auto& [id,t]:types) {
            for (auto& ref:t.bases)
                if (ref.target!=missing) types.at(ref.target).children.push_back(id);
        }
        ready=true;
    }

    // Private and package visibility follow the declaring class. Outside a
    // package, protected members are admitted only for a subclass receiver.
    bool visible(const Member& m,Id owner,Id receiver) const {
        if (m.owner==owner) return true;
        if (m.flags&hidden) return false;
        auto& declaration=types.at(m.owner);
        if (owner!=missing && same_package(declaration,types.at(owner))) return true;
        if (m.flags&subclass) {
            if (owner==missing || receiver!=owner) return false;
            std::vector<Id> parents;
            if (!walk(owner,false,parents)) return false;
            return std::find(parents.begin(),parents.end(),m.owner)!=parents.end();
        }
        return !(m.flags&internal) && !(declaration.flags&internal);
    }

    // Stop at the first declaring depth. A same-arity overload conflict,
    // hidden declaration or incompatible receiver cannot expose a deeper base.
    const Member* lookup(Id receiver,const Access& a,Id owner) const {
        if (receiver==missing) return nullptr;
        auto mode=a.receiver.mode;
        std::vector<Id> queue{receiver};
        std::unordered_set<Id> seen{receiver};
        for (Index begin=0;begin<queue.size();) {
            Index end=queue.size();
            const Member* match=nullptr;
            bool blocked=false;
            for (Index i=begin;i<end;++i) {
                const auto& t=types.at(queue[i]);
                auto it=t.members.find(a.name);
                if (it!=t.members.end() && !(i==0 && (mode&super))) {
                    if (it->second.size()>64) return nullptr;
                    for (const auto& m:it->second) {
                        bool call=a.flags&invoke;
                        if (call!=bool(m.flags&method)) continue;
                        if (call && (a.arity<m.low || a.arity>m.high)) continue;
                        blocked=true;
                        if (!(mode&bare) && (m.flags&shared)!=(mode&shared)) continue;
                        if ((m.flags&hidden) && i!=0) continue;
                        if (!visible(m,owner,receiver)) continue;
                        if (match && match->id!=m.id) return nullptr;
                        match=&m;
                    }
                }
                if (t.bases.size()>hierarchy_limit) return nullptr;
                for (const auto& base:t.bases) {
                    if (base.target==missing || (mode&super && base.site.reason=="implements")) continue;
                    if (seen.insert(base.target).second) queue.push_back(base.target);
                }
                if (queue.size()>hierarchy_limit) return nullptr;
            }
            if (blocked) return match;
            begin=end;
        }
        return nullptr;
    }

    // Resolve the concrete family for this slot and arity. Wide TypeScript
    // families have their own limits, leaving ordinary member lookup bounded.
    std::vector<Id> dispatch_targets(const Access& a,Id receiver,Id selected,
                                     size_t type_limit,size_t target_limit) const {
        std::vector<Id> family;
        if (!walk(receiver,true,family,type_limit)) return {};
        std::vector<Id> alternatives;
        for (Id child:family) {
            if (child==receiver || (types.at(child).flags&deferred)) continue;
            auto implementation=lookup(child,a,child);
            if (!implementation || implementation->id==selected ||
                (implementation->flags&(shared|hidden|deferred))) continue;
            alternatives.push_back(implementation->id);
        }
        std::sort(alternatives.begin(),alternatives.end());
        alternatives.erase(std::unique(alternatives.begin(),alternatives.end()),alternatives.end());
        if (alternatives.size()>target_limit) return {};
        return alternatives;
    }

    // Reuse a TypeScript lookup across call sites with the same receiver,
    // statically selected member and argument shape. The cache is per bind pass.
    const std::vector<Id>& ts_targets(const Access& a,Id receiver,Id selected,
                                      std::vector<Id>& scratch) const {
        DispatchKey key{receiver,selected,a.arity,a.receiver.mode};
        auto cached=ts_dispatch_cache.find(key);
        if (cached!=ts_dispatch_cache.end()) return cached->second;
        scratch=dispatch_targets(a,receiver,selected,ts_dispatch_types,ts_dispatch_targets);
        if (ts_dispatch_cache.size()>=ts_dispatch_cache_entries || types.at(receiver).children.size()<2)
            return scratch;
        return ts_dispatch_cache.emplace(key,std::move(scratch)).first->second;
    }

    // Dispatch edges describe concrete candidates only. The statically selected
    // method remains the sole call target at this coordinate.
    void dispatch(const Access& a,Id receiver,const Member& selected,Graph& graph) const {
        if ((a.receiver.mode&(exact|super)) || (selected.flags&(shared|hidden|sealed))) return;
        const auto& type=types.at(receiver);
        if (type.children.empty()) return;
        std::vector<Id> scratch;
        const std::vector<Id>* alternatives;
        if (type.key.starts_with("T:")) {
            alternatives=&ts_targets(a,receiver,selected.id,scratch);
        } else {
            scratch=dispatch_targets(a,receiver,selected.id,hierarchy_limit,24);
            alternatives=&scratch;
        }
        for (Id target:*alternatives)
            graph.edges.push_back({a.caller,target,{a.line,a.column,a.name,"dispatches_to"}});
    }

    // Resolve a single expression step. A lexical winner is authoritative, and
    // an unresolved factory call cannot establish the chain's next receiver.
    Id bind_site(const Access& a,Id base,const std::vector<Id>& values,
                 std::unordered_map<uint64_t,Id>& calls,Graph& graph) const {
        if (a.caller>=graph.nodes.size() || (a.owner!=missing && a.owner>=graph.nodes.size()))
            throw std::runtime_error("invalid object caller");
        Id owner=a.owner==missing ? missing : base+a.owner;
        if (owner!=missing && !types.contains(owner)) throw std::runtime_error("invalid object owner");
        auto prev=a.receiver.previous;
        Id receiver=prev==missing ? resolve(a.receiver.key) : values.at(prev);
        auto m=lookup(receiver,a,owner);
        Id id=m ? m->id : missing;
        if (a.flags&invoke) {
            auto loc=location(a.line,a.column);
            if (auto old=calls.find(loc);old!=calls.end()) {
                id=old->second;
                // Keep a lexical edge on conflict, but do not propagate an
                // ambiguous receiver into new dispatch or chained calls.
                if (m && m->id!=id) return missing;
                if (!m && (!a.receiver.key.empty() || prev!=missing)) return missing;
            } else if (m) {
                calls[loc]=id;
                graph.edges.push_back({a.caller,id,{a.line,a.column,a.name,"lexical-candidate"}});
            }
            if (m) dispatch(a,receiver,*m,graph);
        } else if (m) {
            if (a.flags&read) graph.edges.push_back({a.caller,id,{a.line,a.column,a.name,"reads_field"}});
            if (a.flags&write) graph.edges.push_back({a.caller,id,{a.line,a.column,a.name,"writes_field"}});
        }
        auto value=returns.find(id);
        return value==returns.end() ? missing : resolve(value->second);
    }

public:
    // Own indexed names, visibility, arity and result types across file buffers.
    void add(View,Id base,const Facts& f) override {
        if (f.objects.empty()) return;
        Reader wire{f.objects};
        Reader input{wire.text()};
        while (!input.empty()) {
            auto d=Declaration::load(input);
            if (d.flags&alias) {
                auto [it,added]=aliases.emplace(d.key,d.result);
                if (!added && it->second!=d.result) it->second.clear();
                continue;
            }
            if (d.id>=f.nodes.size()) throw std::runtime_error("invalid object id");
            auto id=base+d.id;
            if (d.flags&type) {
                auto [it,added]=keys.emplace(d.key,id);
                if (!added) it->second=missing;
                types.emplace(id,Type{d.key,d.flags,{},{},{}});
            } else if (d.flags&(parent|implements)) {
                auto reason=d.flags&parent ? "inherits" : "implements";
                types.at(id).bases.push_back({d.key,{d.low,d.high,d.result,reason}});
            } else {
                if (!d.result.empty()) returns[id]=std::move(d.result);
                auto owner=resolve(d.key);
                if (owner!=missing)
                    types.at(owner).members[f.nodes[d.id].name].push_back({id,owner,d.flags,d.low,d.high});
            }
        }
    }

    // Merge recovered sites with existing lexical calls without duplicating
    // the old unresolved record. Class links use file-local source IDs.
    void bind(View,Id base,const Facts& f,Graph& graph) const override {
        if (f.objects.empty()) return;
        if (!ready) link();
        for (Id i=0;i<f.nodes.size();++i) {
            if (auto t=types.find(base+i);t!=types.end()) {
                for (const auto& ref:t->second.bases)
                    if (ref.target!=missing) graph.edges.push_back({i,ref.target,ref.site});
            }
        }
        std::unordered_map<uint64_t,Id> calls;
        for (const auto& n:graph.nodes)
            for (const auto& site:n.unresolved)
                if (site.reason=="ambiguous") calls[location(site.line,site.column)]=missing;
        for (const auto& edge:graph.edges)
            if (edge.site.reason=="lexical-candidate")
                calls[location(edge.site.line,edge.site.column)]=edge.target;
        Reader input{f.objects};
        input.text();
        std::vector<Id> values;
        while (!input.empty()) {
            auto a=Access::load(input);
            values.push_back(bind_site(a,base,values,calls,graph));
        }
        for (auto& n:graph.nodes)
            std::erase_if(n.unresolved,[&](const Site& s) {
                auto hit=calls.find(location(s.line,s.column));
                return hit!=calls.end() && hit->second!=missing;
            });
    }
};
}

namespace ct {
// Roll back the optional layer atomically if a malformed or over-budget file
// prevents safe extraction. Ordinary language declarations remain available.
void scan_objects(const File& file,Facts& facts,const Project& config,Methods* methods,
                  const ScriptArrows& arrows) {
    auto provider=extra_provider(file.path);
    if (facts.errors || (provider!="native-java" && provider!="native-typescript")) return;
    auto before=facts.nodes.size();
    try { objects::Scanner(file,facts,config,methods,arrows).run(); }
    catch (const extra::Invalid&) {
        facts.nodes.resize(before);
        facts.objects.clear();
        ++facts.errors;
    }
}

std::unique_ptr<Resolver> object_resolver() { return std::make_unique<objects::Indexer>(); }
}
