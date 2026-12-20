#pragma once
#include "objects_facts.hpp"
#include "methods.hpp"
#include "projects.hpp"
#include <filesystem>

namespace ct::objects {
// Source-backed views remain private to the scan. Only qualified type keys and
// aliases of declared module exports survive into the declaration index.
class Syntax {
protected:
    const File& file;
    const Project& config;
    bool java;
    const std::vector<Token> tokens;
    String package, module;
    std::unordered_map<View,String> imports, namespaces;
    Names type_only;
    Writer declarations, accesses;
    size_t budget=32*1024*1024;

    Syntax(const File& f,const Project& project,Methods* cache):
        file(f),config(project),java(f.path.ends_with(".java")),
        tokens(tokenize(f.text,java ? Language::java : Language::ts,cache)),
        package("J:"),module(f.path.substr(0,f.path.rfind('.'))) {}

    View at(Index i) const { return i<tokens.size() ? tokens[i].text : View{}; }
    bool word(Index i) const {
        return i<tokens.size() && !tokens[i].literal && initial(at(i).front());
    }
    Index next(Index i) const {
        if (i<tokens.size() && tokens[i].mate!=none && tokens[i].mate>i) return tokens[i].mate+1;
        return i+1;
    }
    // Limit expansion from repeated long owner strings, imports and names.
    void charge(size_t n) {
        if (n>budget) throw Invalid{};
        budget-=n;
    }
    void declare(const Declaration& d) {
        charge(24+d.key.size()+d.result.size());
        d.save(declarations);
    }

    // Skip bounded generic arguments only at declaration and call boundaries.
    Index angles(Index i) const {
        if (at(i)!="<") return i;
        int depth=0;
        for (Index j=i;j<tokens.size() && j-i<128;++j) {
            if (at(j)=="<") ++depth;
            if (at(j)==">" && !--depth) return j+1;
            if (at(j)==";" || at(j)=="{") break;
        }
        return i;
    }

    // Accept an identifier path, never interpolated or quoted property names.
    String dotted(Index& i) const {
        String name;
        while (word(i)) {
            if (!name.empty()) name+='.';
            name+=at(i++);
            if (name.size()>1024) throw Invalid{};
            if (at(i)!="." || !word(i+1)) break;
            ++i;
        }
        return name;
    }

    // No project-global simple-name fallback. Unqualified Java types belong to
    // their package, TS types to their exact file until explicitly exported.
    String local(View name) const {
        return java ? package+String(name) : "T:"+file.path+"#"+String(name);
    }
    String qualify(View name,bool value=false) const {
        if (name.empty()) return {};
        auto dot=name.find('.');
        auto head=name.substr(0,dot);
        if (value && type_only.contains(head)) return {};
        if (auto it=imports.find(head);it!=imports.end()) {
            if (it->second.empty()) return {};
            return it->second+String(name.substr(head.size()));
        }
        if (dot!=none) {
            if (java) return "J:"+String(name);
            auto ns=namespaces.find(head);
            if (ns==namespaces.end() || ns->second.empty()) return {};
            return ns->second+String(name.substr(dot+1));
        }
        return local(name);
    }

    // Erase type arguments. Arrays, unions and structural types have no single
    // nominal receiver and cannot authorize method or field edges.
    String nominal(Index& i,bool value=false) const {
        auto name=dotted(i);
        i=angles(i);
        if (at(i)=="[" || at(i)=="|" || at(i)=="&" || at(i)=="." || at(i)=="...") return {};
        return qualify(name,value);
    }

    // Conflicting imports must shadow, rather than reveal, a same-file type.
    void remember(std::unordered_map<View,String>& table,View name,const String& target) {
        charge(target.size()+32);
        auto [entry,inserted]=table.emplace(name,target);
        if (!inserted && entry->second!=target) entry->second.clear();
    }

    // Persist only the normalized project-relative identity of a module.
    String prefix(Index i) const {
        if (i>=tokens.size() || !tokens[i].literal) return {};
        auto spec=at(i);
        if (spec.size()<3 || spec.size()>1024 || (spec.front()!='\'' && spec.front()!='"')) return {};
        spec=spec.substr(1,spec.size()-2);
        for (char c:spec)
            if (!initial(c) && !digit(c) && c!='.' && c!='-' && c!='/' && c!='@') return {};
        String path;
        if (spec.starts_with("./") || spec.starts_with("../")) {
            auto relative=(std::filesystem::path(file.path).parent_path()/spec).lexically_normal();
            if (relative==".." || relative.generic_string().starts_with("../")) return {};
            static const Names extensions{".ts",".tsx",".js",".jsx",".cts",".mts",".mjs",".cjs"};
            if (extensions.contains(relative.extension().string())) relative.replace_extension();
            path=relative.generic_string();
        } else path=resolve_alias(config,spec);
        return path.empty() ? String{} : "E:"+path+"#";
    }

    // Named, default and namespace imports may also carry a type-only modifier.
    void es_import(Index i) {
        bool typed=at(i)=="type" && at(i+1)!="from";
        i+=typed;
        View fallback;
        if (word(i)) {
            fallback=at(i++);
            if (at(i)==",") ++i;
        }
        auto group=i;
        if (at(i)=="{") i=next(i);
        else if (at(i)=="*" && at(i+1)=="as" && word(i+2)) i+=3;
        if (at(i)!="from") return;
        auto path=prefix(i+1);
        if (!fallback.empty()) {
            remember(imports,fallback,path.empty() ? String{} : path+"default");
            if (typed) type_only.insert(fallback);
        }
        if (at(group)=="*") {
            remember(namespaces,at(group+2),path);
            if (typed) type_only.insert(at(group+2));
        }
        if (at(group)!="{") return;
        for (Index j=group+1;j<tokens[group].mate;++j) {
            bool only=at(j)=="type" && word(j+1) && at(j+1)!="as";
            if (only) ++j;
            if (!word(j)) continue;
            auto remote=at(j),name=remote;
            if (at(j+1)=="as" && word(j+2)) { name=at(j+2); j+=2; }
            remember(imports,name,path.empty() ? String{} : path+String(remote));
            if (typed || only) type_only.insert(name);
        }
    }

    // Build export redirects after imports are known, including type-only
    // exports of an interface and named forwarding through a barrel file.
    void es_export(Index i) {
        if (at(i)=="default" && word(i+1) && (at(i+2)==";" || i+2==tokens.size()))
            declare({alias,missing,"E:"+module+"#default",qualify(at(i+1))});
        if (at(i)=="type") ++i;
        if (at(i)!="{") return;
        auto after=next(i);
        bool remote=at(after)=="from";
        auto path=remote ? prefix(after+1) : String{};
        if (remote && path.empty()) return;
        for (Index j=i+1;j<tokens[i].mate;++j) {
            if (at(j)=="type" && word(j+1) && at(j+1)!="as") ++j;
            if (!word(j)) continue;
            auto name=at(j),as=name;
            if (at(j+1)=="as" && word(j+2)) { as=at(j+2); j+=2; }
            declare({alias,missing,"E:"+module+"#"+String(as),remote ? path+String(name) : qualify(name)});
        }
    }

    // Record only top-level declarations. Static and wildcard Java imports
    // supply no reliable simple type binding.
    void header() {
        for (Index i=0;i<tokens.size();i=next(i)) {
            if (java && at(i)=="package") {
                Index j=i+1;
                package="J:"+dotted(j)+".";
            }
            if (at(i)!="import") continue;
            if (!java) { es_import(i+1); continue; }
            if (at(i+1)=="static") continue;
            Index j=i+1;
            String name=dotted(j);
            if (at(j)==";" && !name.empty()) remember(imports,at(j-1),"J:"+name);
        }
    }
};
}
