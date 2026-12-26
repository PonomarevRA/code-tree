#pragma once
#include "documents.hpp"
#include <algorithm>

namespace ct::documents::antt_detail {

// A source file contributes exactly one qualified module. Select the nearest
// package directory so a workspace named "lemmas" cannot capture a nested src.
struct Module {
    String root,name;
    bool library=false;

    explicit Module(View path) {
        if (!path.ends_with(".antt") || path.size()>4096) throw Invalid{};
        path.remove_suffix(5);
        auto slash=path.rfind('/');
        View folder;
        size_t start=View::npos;
        for (View area:{"specs/","proofs/","src/","lemmas/"}) {
            auto pos=path.rfind(area);
            if (pos==View::npos || (pos && path[pos-1]!='/')) continue;
            if (start==View::npos || pos>start) { start=pos; folder=area; }
        }
        if (start!=View::npos) {
            if (start) root=path.substr(0,start-1);
            path.remove_prefix(start);
            library=folder=="src/";
        } else if (slash!=View::npos) {
            root=path.substr(0,slash);
            path.remove_prefix(slash+1);
        }
        // The Rattle build mounts lemmas as a subtree of specs. Its prover
        // puts Invariants in a separate library from ordinary proof modules.
        if (folder=="lemmas/") name="specs/Lemmas/"+String(path.substr(folder.size()));
        else if (path=="proofs/Invariants" || path.starts_with("proofs/Invariants/"))
            name="invariants"+String(path.substr(sizeof("proofs/Invariants")-1));
        else name=path;
        if (name.ends_with("/Lib")) name.resize(name.size()-4);
        std::replace(name.begin(),name.end(),'/','.');
    }

    // Match an explicit package name only against the current root.
    // Bare children declared with mod are handled by the lexical scope.
    String imported(View path) const {
        View package=View(root).substr(root.rfind('/')+1);
        bool explicit_package=path.starts_with("package.");
        if (explicit_package) path.remove_prefix(8);
        if (path.starts_with("Rattle.")) {
            path.remove_prefix(7);
            auto dot=path.find('.');
            if (dot==View::npos || (!root.empty() && path.substr(0,dot)!=package)) return {};
            path.remove_prefix(dot+1);
            if (path.starts_with("crate.")) {
                path.remove_prefix(6);
                if (path=="invariants" || path.starts_with("invariants.")) return String(path);
                if (path=="proofs.Impls" || path.starts_with("proofs.Impls.") ||
                    path=="proofs.Invariants" || path.starts_with("proofs.Invariants.")) return {};
            }
            if (path!="specs" && path!="proofs" &&
                !path.starts_with("specs.") && !path.starts_with("proofs.")) return {};
        } else if (library) {
            auto dot=path.find('.');
            auto head=path.substr(0,dot);
            if (!package.empty() && head==package)
                return dot==View::npos ? "src" : "src"+String(path.substr(dot));
            if (explicit_package) return "package."+String(path);
            if (dot==View::npos) return String(path);
            return {};
        } else if (explicit_package) {
            // Keep a symbolic dependency on an external package even when
            // its source is absent. Never treat it as a local child module.
            return "package."+String(path);
        } else if (path.find('.')!=View::npos && !path.starts_with("specs.") &&
                 !path.starts_with("proofs.")) return {};
        return String(path);
    }
};
}
