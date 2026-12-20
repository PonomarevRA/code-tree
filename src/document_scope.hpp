#pragma once
#include "documents.hpp"
#include <algorithm>
#include <unordered_set>

namespace ct::documents {
// Resolve literal paths relative to the submitted file, never the host.
inline String relative_file(View path,View name,View suffix={}) {
    name=trim(name);
    if (name.empty() || name.size()>2048 || name.starts_with('/') ||
        name.find_first_of("\\:$#{}")!=View::npos) return {};
    auto dest=(fs::path(path).parent_path()/name).lexically_normal();
    if (!suffix.empty() && !dest.has_extension()) dest+=suffix;
    auto key=dest.generic_string();
    if (key==".." || key.starts_with("../") || key.size()>4096) return {};
    return key;
}

// Length-prefix paths so arbitrary separators in filenames cannot forge keys.
inline String document_key(View kind,View path,View name) {
    return String(kind)+":"+std::to_string(path.size())+":"+String(path)+String(name);
}

// Keep references until the entire file is seen. A bibliography, import or
// grammar option may follow the first use. Identifiers borrow source spans.
class Scope {
    struct Use { Id from; Pos pos; View name,kind,relation; };
    Output& out;
    View path;
    std::vector<String> imports;
    std::vector<Use> pending;
    std::unordered_set<String> local;
public:
    Scope(Output& output,View source):out(output),path(source) {}

    // Include only explicit direct imports. Bound fan-out of repeated names.
    void add(const String& source) {
        if (source.empty() || source==path || std::find(imports.begin(),imports.end(),source)!=imports.end()) return;
        if (imports.size()>=128) throw Invalid{};
        imports.push_back(source);
    }

    // Record declarations under a namespace shared only by compatible readers.
    void define(Id id,View kind,View name) {
        auto key=document_key(kind,path,name);
        out.define(id,key);
        local.insert(std::move(key));
    }

    void use(Id from,Pos pos,View name,View kind,View relation="uses") {
        if (name.empty() || name.size()>1024) return;
        if (pending.size()>=262144) throw Invalid{};
        pending.push_back({from,pos,name,kind,relation});
    }

    // Register each possible destination separately for incremental rebinding.
    // Optional references model macros and commands supplied by the runtime.
    void finish() {
        for (auto& u:pending) {
            auto key=document_key(u.kind,path,u.name);
            bool here=local.contains(key);
            if (!here && imports.empty() && u.relation=="uses?") continue;
            Writer keys;
            keys.data="doc:";
            keys.text(u.relation);
            keys.text(key);
            out.dependency(key);
            if (!here) for (auto& source:imports) {
                auto alternate=document_key(u.kind,source,u.name);
                keys.text(alternate);
                out.dependency(alternate);
            }
            out.reference(u.from,u.pos,u.name,keys.data);
        }
    }
};

// The page starts at 1:1. All real declarations start after syntax markers.
inline Id page(Output& out,const File& file,View kind) {
    Id id=out.node({1,1},file.path,kind);
    out.define(id,"includes:doc:"+file.path);
    return id;
}
}
