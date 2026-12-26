#pragma once
#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

namespace ct::proofs {

// Lean.Elab.Open resolves each simple open in the environment extended by
// its predecessors. Retain *all* matching parents, never just the first.
class OpenPaths {
    using View=std::string_view;
    using String=std::string;
    std::vector<String> paths;
    String candidate;
    bool complete=true;

    // Bound branching on adversarial runs of opens. An incomplete candidate
    // set cannot safely resolve a term, even when only one match was seen.
    void append() {
        if (std::find(paths.begin(),paths.end(),candidate)!=paths.end()) return;
        if (paths.size()>=128) complete=false;
        else paths.push_back(candidate);
    }

public:
    void clear() { paths.clear(); complete=true; }

    // Only the closest lexical namespace competes with prior simple opens.
    // A selective open must come last so it never supplies a new parent.
    template<class Exists>
    void add(View scope,View name,Exists exists) {
        if (!complete) return;
        size_t parents=paths.size();
        if (name.starts_with("_root_.")) {
            scope={};
            name.remove_prefix(7);
            parents=0;
        }
        for (;;) {
            candidate.assign(scope).append(name);
            if (exists(candidate)) { append(); break; }
            if (scope.empty()) break;
            scope.remove_suffix(1);
            scope=scope.substr(0,scope.rfind('.')+1);
        }
        for (size_t i=0;i<parents && complete;++i) {
            if (paths[i].size()+1+name.size()>4096) continue;
            candidate.assign(paths[i]).append(".").append(name);
            if (exists(candidate)) append();
        }
    }

    // Use the resolved absolute path, without walking the ancestors again.
    template<class Match>
    void each(View term,Match match) {
        if (!complete) return;
        for (const auto& path:paths) {
            candidate.assign(path).append(".").append(term);
            if (!match(candidate)) break;
        }
    }
};

// Views point into keys of the owning declaration table. An escaped
// component may contain a dot that is not a namespace separator.
template<class Register>
void namespace_prefixes(std::string_view path,Register record) {
    for (size_t i=0;i<path.size();++i) {
        if (path[i]=='.') record(path.substr(0,i));
        else if (path.substr(i).starts_with("«")) {
            auto end=path.find("»",i+2);
            if (end==path.npos) return;
            i=end+1;
        }
    }
}
}
