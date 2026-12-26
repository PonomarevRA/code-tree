#pragma once
#include "facts.hpp"
#include "wire.hpp"
#include <unordered_map>

namespace ct::symbols {
using View=std::string_view;
using String=std::string;
constexpr Id missing=UINT32_MAX;
struct Invalid {};
struct Pos { Id line,column; };

// A scanner owns its output until the file has been validated. Bound expansion
// of repeated paths, identifiers and dependency keys on untrusted documents.
class Output {
    const File& file;
    String language;
    size_t left=32u<<20;
    Writer defs,refs;
    Facts facts;
    std::unordered_map<uint64_t,Id> positions;

    void charge(size_t bytes) {
        if (bytes>left) throw Invalid{};
        left-=bytes;
    }
public:
    Output(const File& input,String kind):file(input),language(std::move(kind)) {}
    Id node(Pos pos,View name,View kind,View signature={}) {
        auto key=(uint64_t(pos.line)<<32)|pos.column;
        auto [it,unique]=positions.try_emplace(key,Id(facts.nodes.size()));
        if (!unique) return it->second;
        if (signature.empty()) signature=name;
        charge(256+file.path.size()+name.size()+signature.size());
        facts.nodes.push_back({file.path,pos.line,pos.column,String(name),String(kind),String(signature),language});
        return it->second;
    }
    // Anchors are synthetic and may not share a coordinate with a real key.
    Id anchor(View kind) {
        Id col=1;
        while (positions.contains((uint64_t(1)<<32)|col)) ++col;
        return node({1,col},file.path,kind);
    }
    // Optional and rest parameters share the resolver's closed arity interval.
    void define_range(Id id,const String& key,Id minimum,Id maximum) {
        charge(80+key.size()*2);
        defs.number(id);
        defs.text(key);
        defs.number(minimum);
        defs.number(maximum);
        facts.provides.push_back(key);
    }
    void define(Id id,const String& key,Id arity=0) { define_range(id,key,arity,arity); }

    // Index membership without a declaration, e.g. methods of a receiver
    // defined in a different file. The binder still checks exact names.
    void provide(const String& key) {
        charge(32+key.size());
        facts.provides.push_back(key);
    }

    // Re-export a qualified binding. Keep the remote posting in the
    // invalidation graph even while the target is missing or ambiguous.
    void forward(const String& key,const String& remote) {
        charge(32+key.size()+remote.size());
        defs.number(missing);
        defs.text(key);
        defs.text(remote);
        provide(key);
        dependency(remote);
    }

    // A single use can depend on several explicitly imported modules. Keep
    // each export key visible to incremental invalidation and candidate scans.
    void dependency(const String& key) {
        charge(32+key.size());
        facts.requires_keys.push_back(key);
    }
    // Composite references already registered each dependency. Do not add
    // the serialized list itself to the reverse lookup index.
    void reference(Id from,Pos pos,View name,const String& key,Id arity=0) {
        charge(80+name.size()+key.size()*2);
        refs.number(from);
        refs.number(pos.line);
        refs.number(pos.column);
        refs.text(name);
        refs.text(key);
        refs.number(arity);
    }
    void use(Id from,Pos pos,View name,const String& key,Id arity=0) {
        reference(from,pos,name,key,arity);
        facts.requires_keys.push_back(key);
    }
    // Local links use the existing relative-edge stream. Charge their entire
    // encoded size, including names repeated by many incoming references.
    void local_link(Id source,Id target,Pos pos,View relation) {
        if (source>=facts.nodes.size() || target>=facts.nodes.size()) throw Invalid{};
        auto& name=facts.nodes[target].name;
        charge(64+name.size()+relation.size());
        Writer out;
        out.data.swap(facts.hardware);
        out.number(source);
        out.number(target);
        out.number(pos.line);
        out.number(pos.column);
        out.text(name);
        out.text(relation);
        out.data.swap(facts.hardware);
    }

    void child(Id parent,Id member,Pos pos,View name) {
        if (parent==missing || parent==member) return;
        auto key="contains:"+file.path+":"+std::to_string(member);
        define(member,key);
        use(parent,pos,name,key);
    }
    Facts finish() {
        facts.declarations=std::move(defs.data);
        facts.references=std::move(refs.data);
        return std::move(facts);
    }
};

inline bool space(char c) { return c==' ' || c=='\t' || c=='\n' || c=='\r'; }
inline View trim(View text) {
    while (!text.empty() && space(text.front())) text.remove_prefix(1);
    while (!text.empty() && space(text.back())) text.remove_suffix(1);
    return text;
}
}
