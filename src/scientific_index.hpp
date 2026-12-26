#pragma once
#include "wire.hpp"
#include <unordered_set>
#include <unordered_map>

namespace ct::science {
using View=std::string_view;
using String=std::string;

// Pointers into the node-based map remain stable across rehashes. Files
// absent from the stream have no definitions, even when referenced often.
struct Unit {
    std::vector<const Unit*> parents,children;
    std::vector<std::pair<String,const Unit*>> external;
    std::unordered_map<String,Id> names;
};

class Visibility {
    std::unordered_set<const Unit*> visible;
    std::unordered_map<View,std::vector<const Unit*>> aliases;
    std::unordered_set<size_t> lengths;

    // A shared preamble does not merge independent books. Without a unique
    // parent context, only use the file's own forward closure. Cycles terminate.
    static const Unit* root(const Unit* file) {
        if (file->parents.empty()) return file;
        std::unordered_set<const Unit*> seen{file};
        std::vector<const Unit*> queue{file};
        const Unit* result=nullptr;
        for (size_t i=0;i<queue.size();++i) {
            auto current=queue[i];
            if (current->parents.empty()) {
                if (result) return file;
                result=current;
            }
            for (auto parent:current->parents)
                if (seen.insert(parent).second) queue.push_back(parent);
        }
        return result?result:file;
    }
public:
    // Compute membership once per binding pass over a file. Keep no
    // all-pairs closure and no copy of the book's declaration table.
    void open(const Unit& file) {
        auto start=root(&file);
        std::vector<const Unit*> queue{start};
        visible.insert(start);
        for (size_t i=0;i<queue.size();++i) {
            auto current=queue[i];
            for (auto& [prefix,target]:current->external) {
                aliases[prefix].push_back(target);
                lengths.insert(prefix.size());
            }
            for (auto child:current->children)
                if (visible.insert(child).second) queue.push_back(child);
        }
    }

    bool contains(const Unit* unit) const { return visible.contains(unit); }
    bool empty() const { return visible.empty(); }

    // xr prefixes are literals. Two overlapping prefixes may each point
    // to a real declaration and must both participate in ambiguity checks.
    template<class Accept>
    void imported(View label,Accept accept) const {
        // Group by prefix length to avoid scanning a whole bibliography
        // of xr destinations at each reference site.
        for (auto length:lengths) {
            if (length>label.size()) continue;
            auto alias=aliases.find(label.substr(0,length));
            if (alias==aliases.end()) continue;
            auto suffix="label:"+String(label.substr(length));
            for (auto target:alias->second) {
                auto match=target->names.find(suffix);
                if (match!=target->names.end()) accept(match->second);
            }
        }
    }
};

class Index {
    struct Candidate { const Unit* unit; Id id; };
    std::unordered_map<String,Unit> units;
    std::unordered_map<String,std::vector<Candidate>> declarations;
    static constexpr Id missing=UINT32_MAX;

    // Only an explicit input creates a document context. A shared .bib
    // file keeps its own crossrefs local even if used by only one book.
    void input(Unit& parent,View destination) {
        auto& child=units[String(destination)];
        parent.children.push_back(&child);
        if (destination.ends_with(".bib") || destination.ends_with(".sty") ||
            destination.ends_with(".cls")) return;
        child.parents.push_back(&parent);
    }

public:
    // These records have passed the ordinary declaration ID bounds checks.
    void add(View path,View key,Id id) {
        auto& unit=units[String(path)];
        if (key.starts_with("scope:")) return;
        if (key.starts_with("input:")) return input(unit,key.substr(6));
        if (key.starts_with("xr:")) {
            Reader fields{key.substr(3)};
            String prefix(fields.text());
            auto& target=units[String(fields.text())];
            fields.end();
            unit.external.emplace_back(std::move(prefix),&target);
            return;
        }
        declarations[String(key)].push_back({&unit,id});
        if (key.starts_with("label:")) {
            auto [it,added]=unit.names.emplace(key,id);
            if (!added && it->second!=id) it->second=missing;
        }
    }

    // Distinct declarations compete even when one is in the current file.
    // A repeated path to the very same declaration is harmless.
    void bind(Visibility& scope,View path,View domain,Id caller,Site site,Graph& graph) const {
        if (scope.empty()) scope.open(units.at(String(path)));
        Id found=missing;
        bool conflict=false;
        auto accept=[&](Id id) {
            if (id==missing || (found!=missing && found!=id)) conflict=true;
            else found=id;
        };
        auto lookup=[&](View kind) {
            auto it=declarations.find(String(kind)+":"+site.name);
            if (it==declarations.end()) return;
            for (auto item:it->second) {
                if (scope.contains(item.unit)) accept(item.id);
                if (conflict) return;
            }
        };
        bool optional=domain=="cmd" || domain=="env";
        if (domain=="typst-ref") {
            lookup("typst");
            lookup("bib");
        } else {
            lookup(domain);
            if (domain=="label") scope.imported(site.name,accept);
        }
        if (conflict) site.reason="ambiguous";
        else if (found!=missing) {
            site.reason=optional?"uses":"links";
            graph.edges.push_back({caller,found,std::move(site)});
            return;
        }
        if (!optional || conflict) graph.nodes[caller].unresolved.push_back(std::move(site));
    }
};
}
