#pragma once
#include "wire.hpp"
#include "proof/opens.hpp"
#include <algorithm>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

namespace ct::proofs {
using View=std::string_view;
using String=std::string;
constexpr Id absent=UINT32_MAX;
constexpr View blueprint="lean:blueprint:",environment="lean:scope:";

// Intern imports before their destination is known. Different source roots
// claiming the same module are ambiguous regardless of registration order.
class Index {
    friend class Lookup;
    struct Import { Id module; bool exported; };
    struct Module { std::vector<Import> imports; Id consumers=0; bool present=false,ambiguous=false; };
    struct Definition { Id module,node,next; };
    std::unordered_map<String,Id> files,heads,duplicates;
    std::vector<Module> modules;
    std::vector<Definition> definitions;
    std::unordered_set<View> tails;
    std::unordered_set<Id> protected_rules;
    std::unordered_set<Id> receivers;
    std::unordered_map<Id,View> nominals;
    std::unordered_set<String> types;
    struct Result { View type; Id arguments; };
    std::unordered_map<Id,Result> results;
    std::unordered_map<String,std::vector<Id>> qualified_types;
    std::unordered_map<View,std::vector<Id>> namespaces;

    // A frequently imported library can publicly re-export thousands of
    // modules. Cache just those wide closures within a fixed memory budget.
    using Bits=std::vector<uint64_t>;
    mutable std::once_flag ready;
    mutable std::unordered_map<Id,Bits> wide;

    // Public edges only. The first hop of the requesting file is handled
    // separately so a private import never leaks through this fast path.
    Bits closure(Id root,size_t words) const {
        Bits bits(words);
        std::vector<Id> pending{root};
        bits[root/64]|=uint64_t{1}<<(root%64);
        for (size_t i=0;i<pending.size();++i) {
            for (auto [id,exported]:modules[pending[i]].imports) {
                if (!exported || modules[id].ambiguous) continue;
                auto mask=uint64_t{1}<<(id%64);
                if (bits[id/64]&mask) continue;
                bits[id/64]|=mask;
                pending.push_back(id);
            }
        }
        return bits;
    }

    // Registering definitions is complete before the first reader binds.
    void prepare() const {
        std::call_once(ready,[this] {
            size_t words=(modules.size()+63)/64;
            size_t limit=std::min<size_t>(32,(8u<<20)/(words*sizeof(uint64_t)));
            for (Id id=0;id<modules.size() && wide.size()<limit;++id) {
                const auto& module=modules[id];
                if (!module.ambiguous && module.consumers>=8 && module.imports.size()>=256)
                    wide.emplace(id,closure(id,words));
            }
        });
    }

    // Mirror the source-root convention used by the module anchor.
    static String module_name(View path) {
        if (path.starts_with("src/")) path.remove_prefix(4);
        String name(path.substr(0,path.rfind('.')));
        std::replace(name.begin(),name.end(),'/','.');
        return name;
    }

    // Input order affects only dense IDs, never candidate priority.
    Id intern(String name) {
        auto [it,fresh]=files.try_emplace(std::move(name),Id(modules.size()));
        if (fresh) modules.emplace_back();
        return it->second;
    }

public:
    // Resolve imports by logical name, but keep the imports *of* each
    // physical file distinct even when A.lean and src/A.lean both exist.
    Id file(View path) {
        Id id=intern(module_name(path));
        if (modules[id].present) {
            modules[id].ambiguous=true;
            id=Id(modules.size());
            modules.emplace_back();
            modules[id].ambiguous=true;
            duplicates.emplace(path,id);
        }
        modules[id].present=true;
        return id;
    }

    // Only the second and later sources need a distinct physical key.
    Id consumer(View path) const {
        auto it=files.find(module_name(path));
        if (it==files.end()) return absent;
        Id id=it->second;
        if (modules[id].ambiguous) {
            auto duplicate=duplicates.find(String(path));
            if (duplicate!=duplicates.end()) return duplicate->second;
        }
        return id;
    }

    // Store a definition once. Views point into stable unordered_map keys.
    void add(Id module,Id node,View key,View name,Id arguments) {
        if (key=="lean:public-import" || key=="lean:private-import") {
            auto destination=intern(String(name));
            ++modules[destination].consumers;
            modules[module].imports.push_back({destination,key=="lean:public-import"});
            return;
        }
        if (key=="lean:protected") { protected_rules.insert(node); return; }
        if (key=="lean:receiver") { receivers.insert(node); return; }
        if (key.starts_with("lean:nominal:")) {
            auto type=key.substr(sizeof("lean:nominal:")-1);
            auto dot=type.rfind('.');
            nominals.emplace(node,*types.emplace(type).first);
            if (dot!=View::npos) qualified_types[String(type.substr(dot+1))].push_back(module);
            return;
        }
        if (key.starts_with("lean:result:")) {
            auto type=types.emplace(key.substr(sizeof("lean:result:")-1)).first;
            results.emplace(node,Result{*type,arguments});
            return;
        }
        if (!key.starts_with(blueprint)) throw std::runtime_error("invalid Lean export");
        auto [head,fresh]=heads.try_emplace(String(key.substr(blueprint.size())),absent);
        if (fresh) {
            View full=head->first;
            tails.insert(full.substr(full.rfind('.')+1));
        }
        namespace_prefixes(head->first,[&](View path) {
            auto& owners=namespaces[path];
            if (owners.empty() || owners.back()!=module) owners.push_back(module);
        });
        definitions.push_back({module,node,head->second});
        head->second=Id(definitions.size()-1);
    }
};

// One short-lived, incremental breadth-first walk per *consumer*, shared
// by all names in that file. Never materialize a project-wide closure.
class Lookup {
    const Index& index;
    Id base;
    std::unordered_map<View,Id> locals;
    std::unordered_set<View> local_tails;
    std::vector<uint64_t> seen;
    std::vector<Id> pending;
    size_t next=0;
    View prefix;
    OpenPaths opens;
    std::unordered_map<View,Id> local_spaces;
    String scratch;
    Id source=absent,target=absent;
    bool collision=false;

    // Mark before enqueueing so diamonds and cycles cost one visit each.
    void enqueue(Id module) {
        auto& word=seen[module/64];
        auto mask=uint64_t{1}<<(module%64);
        if (word&mask || (module!=source && index.modules[module].ambiguous)) return;
        word|=mask;
        pending.push_back(module);
    }

    // Private edges are available directly but not through a re-export.
    bool visible(Id module) {
        if (source==absent || module==source) return false;
        if (seen.empty()) {
            index.prepare();
            seen.resize((index.modules.size()+63)/64);
            enqueue(source);
        }
        while (!(seen[module/64]&(uint64_t{1}<<(module%64)))) {
            if (next==pending.size()) return false;
            Id id=pending[next++];
            if (id!=source && !index.wide.empty()) {
                auto hit=index.wide.find(id);
                if (hit!=index.wide.end()) {
                    for (size_t i=0;i<seen.size();++i) seen[i]|=hit->second[i];
                    continue;
                }
            }
            for (auto edge:index.modules[id].imports)
                if (id==source || edge.exported) enqueue(edge.module);
        }
        return true;
    }

    // A blueprint names the exact declaration independently of Lean imports.
    // Multiple accessible providers of one name always block a guess.
    bool match(const String& name,bool document=false,bool bare=false) {
        if (!document) {
            auto local=locals.find(name);
            if (local!=locals.end()) {
                if (bare && index.protected_rules.contains(local->second)) return false;
                if (local->second==absent || (target!=absent && target!=local->second)) collision=true;
                target=local->second;
                return true;
            }
        }
        auto it=index.heads.find(name);
        if (it==index.heads.end()) return false;
        bool found=false;
        for (Id id=it->second;id!=absent;) {
            auto def=index.definitions[id];
            if ((!bare || !index.protected_rules.contains(def.node)) && (document || visible(def.module))) {
                if (target!=absent && target!=def.node) { collision=true; return true; }
                target=def.node;
                found=true;
            }
            id=def.next;
        }
        return found;
    }

    // Nearest namespace wins, including intermediate ancestors of A.B.C.
    bool lexical(View scope,View name,bool bare) {
        if (name.starts_with("_root_.")) return match(scratch.assign(name.substr(7)));
        for (;;) {
            if (match(scratch.assign(scope).append(name),false,bare)) return true;
            if (scope.empty()) return false;
            scope.remove_suffix(1);
            scope=scope.substr(0,scope.rfind('.')+1);
        }
    }

    // An unrelated or private module must not shadow an accessible parent.
    bool known_namespace(View name,Id at) {
        auto local=local_spaces.find(name);
        if (local!=local_spaces.end() && local->second<=at) return true;
        auto it=index.namespaces.find(name);
        if (it==index.namespaces.end()) return false;
        for (Id module:it->second)
            if (visible(module)) return true;
        return false;
    }

    // Preserve where each open was declared across nested namespaces.
    void context(View path,View data) {
        Reader input{data};
        prefix=input.text();
        if (source==absent) source=index.consumer(path);
        opens.clear();
        while (!input.empty()) {
            auto scope=input.text();
            auto path_name=input.text();
            Id at=input.number();
            opens.add(scope,path_name,[this,at](View name) { return known_namespace(name,at); });
        }
    }

    // A protected generated theorem requires qualification. A bare tactic
    // can also occur in a nested proof, outside the tactic fast path.
    void resolve(View name) {
        View tail=name.substr(name.rfind('.')+1);
        if (!index.tails.contains(tail) && !local_tails.contains(tail)) return;
        if (lexical(prefix,name,name.find('.')==View::npos) || name.starts_with("_root_.")) return;
        opens.each(name,[this,name](const String& key) {
            match(key,false,name.find('.')==View::npos);
            return !collision;
        });
    }

    // Resolve an explicit binder type in the recorded scope, then look
    // up its exact member. Never retry the same suffix on another type.
    void typed_member(View type,View name) {
        auto dot=name.find('.');
        if (dot==View::npos) return;
        auto tail=name.substr(dot+1);
        if (!index.tails.contains(tail) && !local_tails.contains(tail)) return;
        resolve(type);
        auto nominal=index.nominals.find(target);
        target=absent;
        if (collision || nominal==index.nominals.end()) return;
        match(scratch.assign(nominal->second).append(name.substr(dot)));
        if (!index.receivers.contains(target)) target=absent;
    }

    // Resolve the receiver, its result after the written arguments, and
    // finally a real member. Parenthesized terms already visit the receiver
    // at its own position, whereas a single dotted token needs two edges.
    void member(Id caller,const Site& site,View value,Id arguments,Graph& graph) {
        View name=site.name;
        auto dot=name.rfind('.');
        if (dot==View::npos || name.find("«")!=View::npos) return;
        auto tail=name.substr(dot+1);
        if (!index.tails.contains(tail) && !local_tails.contains(tail)) return;
        bool separate=!value.empty();
        if (!separate) value=name.substr(0,dot);
        resolve(value);
        Id receiver=target;
        target=absent;
        // An ambiguous prefix is not evidence that the full path has
        // competing members. Keep the original unresolved site intact.
        if (collision) { collision=false; return; }
        if (receiver==absent || receiver==base+caller) return;
        auto result=index.results.find(receiver);
        if (result==index.results.end() || arguments!=result->second.arguments) return;
        scratch.assign(result->second.type);
        // Competing qualified types require the declaration's full Lean
        // environment, which a consumer's imports cannot reconstruct.
        auto shadow=index.qualified_types.find(scratch);
        if (shadow!=index.qualified_types.end()) {
            for (Id module:shadow->second)
                if (module==source || visible(module)) return;
        }
        match(scratch);
        Id type=target;
        target=absent;
        if (collision) { collision=false; return; }
        if (!index.nominals.contains(type)) return;
        match(scratch.append(name.substr(dot)));
        if (collision || target==base+caller || !index.receivers.contains(target)) {
            target=absent;
            return;
        }
        if (!separate)
            graph.edges.push_back({caller,receiver,{site.line,site.column,String(value),"uses"}});
    }

public:
    Lookup(const Index& entries,Id offset):index(entries),base(offset) {}

    // Short tokens include tactics and prelude names. Only keep them on
    // positive evidence or a real conflict, never as speculative misses.
    void bind(View path,View key,Id caller,Site site,Id arguments,Graph& graph) {
        if (key.starts_with(environment)) { context(path,key.substr(environment.size())); return; }
        if (key.starts_with("lean:local:")) {
            key.remove_prefix(sizeof("lean:local:")-1);
            auto [it,unique]=locals.emplace(key,base+caller);
            if (!unique) it->second=absent;
            if (unique) namespace_prefixes(key,[this](View path) { local_spaces.try_emplace(path,Id(locals.size())); });
            local_tails.insert(key.substr(key.rfind('.')+1));
            return;
        }
        target=absent;
        collision=false;
        if (key.starts_with("lean:project:")) {
            member(caller,site,key.substr(sizeof("lean:project:")-1),arguments,graph);
            if (target==absent || collision) return;
        } else if (key.starts_with("lean:typed:") || key.starts_with("lean:witness:")) {
            bool report=key.starts_with("lean:witness:");
            auto length=report ? sizeof("lean:witness:")-1 : sizeof("lean:typed:")-1;
            typed_member(key.substr(length),site.name);
            if (!report && (target==absent || collision)) return;
        } else if (key.starts_with(blueprint)) match(scratch.assign(key.substr(blueprint.size())),true);
        else if (key=="lean:tactic" || key=="lean:syntax-use") {
            // Reserved tactic keywords can precede the first scope record.
            if (source==absent) source=index.consumer(path);
            if (!match(scratch.assign("#tactic:").append(site.name))) {
                if (key=="lean:syntax-use") return;
                resolve(site.name);
            }
        } else resolve(site.name);
        if ((key=="lean:use" || key=="lean:dot") && target==absent && !collision)
            member(caller,site,{},0,graph);
        if (key=="lean:dot" && (collision || target==absent)) return;
        if (collision) site.reason="ambiguous";
        else if (target!=absent) {
            if (target==base+caller) return;
            site.reason="uses";
            graph.edges.push_back({caller,target,std::move(site)});
            return;
        } else if (key=="lean:try" || key=="lean:tactic") return;
        graph.nodes[caller].unresolved.push_back(std::move(site));
    }
};
}
