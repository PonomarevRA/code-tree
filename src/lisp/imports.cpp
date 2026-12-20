#include "lisp/imports.hpp"
#include "lisp/forms.hpp"
#include <filesystem>

namespace ct::lisp {
// Translate just the value exports visible at this import site.
View Import::remote(View name) const {
    if (!name.starts_with(prefix)) return {};
    name.remove_prefix(prefix.size());
    auto it=aliases.find(name);
    if (it!=aliases.end()) return it->second;
    if (only || hidden.contains(name)) return {};
    return name;
}

// All possible suppliers must participate in invalidation, including a
// currently absent module that may later make a unique call ambiguous.
String Modules::resolve(View name,Output& out) const {
    std::set<String> candidates;
    for (auto& item:imports) {
        auto remote=item.remote(name);
        if (!remote.empty()) candidates.emplace(item.module+String(remote));
    }
    if (candidates.empty()) return {};
    if (candidates.size()==1) return *candidates.begin();
    Writer bundle;
    bundle.data="lisp:imports:";
    for (auto& key:candidates) {
        out.dependency(key);
        bundle.text(key);
    }
    return std::move(bundle.data);
}

namespace {
// Length prefixes separate path components even when names contain colons.
String part(View name) { return std::to_string(name.size())+":"+String(name); }
String project_file(View path) { return "lisp:export:file:"+part(path); }

class Collector final : private detail::Forms {
    View path;
    Modules result;
    bool library_seen=false;

    // Only literal relative paths are safe to interpret without a loader.
    String identity(Id spec) const {
        if (tree[spec].kind==Kind::string) {
            auto raw=tree[spec].text;
            if (raw.empty() || raw.size()>4096 || raw.find_first_of("\\:\n\r")!=View::npos ||
                raw.front()=='/' || raw.find('\0')!=View::npos) return {};
            auto p=(std::filesystem::path(path).parent_path()/raw).lexically_normal().generic_string();
            if (p==".." || p.starts_with("../")) return {};
            return project_file(p);
        }
        if (!list(spec) || spec+1==next(spec)) return {};
        String key="lisp:export:lib:";
        for (Id i=spec+1;i<next(spec);i=next(i)) {
            if (atom(i).empty()) return {};
            key+=part(atom(i));
            if (key.size()>4096) throw Invalid{};
        }
        return key+"!";
    }

    // Handle single-level Racket require transformers and Scheme import sets.
    // Unknown nested transformers and phase-specific imports stay unresolved.
    void include(Id spec) {
        Import item;
        auto op=head(spec);
        Id base=spec,end=next(spec);
        if (op=="prefix" || op=="prefix-in") {
            if (spec+2>=end || next(spec+2)>=end || next(next(spec+2))!=end) return;
            base=op=="prefix" ? spec+2 : next(spec+2);
            item.prefix=atom(op=="prefix" ? next(base) : spec+2);
            if (item.prefix.empty()) return;
        } else if (op=="only" || op=="only-in" || op=="except" || op=="except-in" ||
                   op=="rename" || op=="rename-in") {
            base=spec+2;
            if (base>=end) return;
            item.only=op=="only" || op=="only-in";
            for (Id i=next(base);i<end;i=next(i)) {
                if (name(i)) {
                    if (item.only) item.aliases.emplace(atom(i),atom(i));
                    else item.hidden.insert(atom(i));
                } else if (list(i) && next(i)==i+3 && name(i+1) && name(i+2)) {
                    item.hidden.insert(atom(i+1));
                    item.aliases.emplace(atom(i+2),atom(i+1));
                } else return;
            }
        }
        item.module=identity(base);
        if (item.module.empty()) return;
        if (result.imports.size()>=64) throw Invalid{};
        result.imports.push_back(std::move(item));
    }

    // Only direct names, aliases and all-defined-out expose local procedures.
    void expose(Id spec) {
        auto op=head(spec);
        if (name(spec)) result.exported.emplace(atom(spec),atom(spec));
        else if (op=="all-defined-out") result.all=true;
        else if (op=="rename" && next(spec)==spec+4 && name(spec+2) && name(spec+3))
            result.exported.emplace(atom(spec+2),atom(spec+3));
        else if (op=="rename-out" || op=="rename") {
            for (Id i=spec+2;i<next(spec);i=next(i))
                if (list(i) && next(i)==i+3 && name(i+1) && name(i+2))
                    result.exported.emplace(atom(i+1),atom(i+2));
        }
    }

    // Descend only into transparent module bodies. Combining independent
    // libraries under one identity would publish private names.
    void collect(Id first,Id end,unsigned depth) {
        if (depth>128) throw Invalid{};
        for (Id i=first;i<end;i=next(i)) {
            auto op=head(i);
            if (op=="begin") collect(i+2,next(i),depth+1);
            if ((op=="define-library" || op=="library") && i+2<next(i)) {
                if (library_seen) throw Invalid{};
                library_seen=true;
                result.module=identity(i+2);
                collect(next(i+2),next(i),depth+1);
            } else if (op=="provide" || op=="export") {
                for (Id j=i+2;j<next(i);j=next(j)) expose(j);
            } else if (op=="require" || op=="import") {
                for (Id j=i+2;j<next(i);j=next(j)) include(j);
            }
        }
    }
public:
    Collector(const Tree& tree,View file):Forms(tree),path(file) {}
    Modules run() {
        result.module=project_file(path);
        collect(0,Id(tree.size()),0);
        return std::move(result);
    }
};
}
Modules modules(const Tree& tree,View path) { return Collector(tree,path).run(); }
}
