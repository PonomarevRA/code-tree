#pragma once
#include "facts.hpp"
#include "wire.hpp"
#include <filesystem>
#include <unordered_map>
#include <unordered_set>

namespace ct::extra {
// Only delivered, quoted headers can prove an imported wrapper. Track
// the active include positions and macro shapes without holding source bytes.
class CppMacroIndex {
    struct Header {
        std::unordered_map<std::string,bool> macros;
        std::vector<std::pair<Id,std::string>> includes;
    };
    std::unordered_map<std::string,Header> headers;

    // Quoted includes try the including directory, then the project root.
    // The index never opens a file and doesn't guess external SDK paths.
    auto header(View source,const std::string& name) const {
        namespace fs=std::filesystem;
        auto relative=(fs::path(source).parent_path()/name).lexically_normal().generic_string();
        auto local=headers.find(relative);
        return local!=headers.end() ? local : headers.find(fs::path(name).lexically_normal().generic_string());
    }

public:
    // Register paths with empty facts too, because a nearer file can shadow
    // a project-root header even when it exports no inspected macros.
    void add(View path,View modules) {
        auto& includes=headers[std::string(path)].includes;
        Reader input{modules};
        while (!input.empty()) {
            auto kind=input.text();
            auto name=input.text();
            auto line=input.number();
            input.number(); // column
            if (kind!="includes" || name.empty() || name.starts_with('/') || name.find(':')!=View::npos)
                continue;
            includes.emplace_back(line,name);
        }
    }

    // A reachable opaque declaration removes the right to infer an expansion.
    void macro(View path,View name,bool identity) {
        auto& macros=headers[std::string(path)].macros;
        auto [it,inserted]=macros.try_emplace(std::string(name),identity);
        if (!inserted) it->second &= identity;
    }

    // Exclude definitions in the consumer, which the lexer checked at the use
    // site, and includes below the class. Exhausting the search budget abstains.
    bool identity(const std::string& path,const std::string& macro,Id line,bool local) const {
        auto root=headers.find(path);
        if (root==headers.end()) return false;
        using Entry=decltype(root);
        std::vector<Entry> pending{root};
        std::unordered_set<const Header*> visited{&root->second};
        bool found=local;
        size_t budget=1024;
        for (size_t i=0;i<pending.size();++i) {
            auto current=pending[i];
            if (i) {
                auto definition=current->second.macros.find(macro);
                if (definition!=current->second.macros.end()) {
                    if (!definition->second) return false;
                    found=true;
                }
            }
            for (const auto& [position,name]:current->second.includes) {
                if (!i && position>=line) continue;
                if (!budget--) return false;
                auto next=header(current->first,name);
                if (next!=headers.end() && visited.insert(&next->second).second)
                    pending.push_back(next);
            }
        }
        return found;
    }
};
}
