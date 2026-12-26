#pragma once
#include "report.hpp"
#include <charconv>
#include <unordered_map>

namespace ct::trace {
// Parse from the right so path punctuation cannot be mistaken for a coordinate.
inline Id component(Text& text) {
    auto split=text.rfind(':');
    if (split==Text::npos) throw std::invalid_argument("trace expects file:line:column");
    Id value=0;
    auto end=text.data()+text.size();
    auto result=std::from_chars(text.data()+split+1,end,value);
    if (result.ec!=std::errc{} || result.ptr!=end || !value || value==none)
        throw std::invalid_argument("invalid trace coordinate");
    text=text.substr(0,split);
    return value;
}

// Pin borrowed method and value references until the report has been written.
class Lookup {
    Source& source;
    const Snapshot& graph;
    std::unordered_map<std::string,std::shared_ptr<const FileFacts>> files;
    std::unordered_map<Id,const Method*> methods;

    const FileFacts& file(Text path) {
        auto [it,inserted]=files.try_emplace(std::string(path));
        if (inserted) it->second=source.load(path);
        return *it->second;
    }

    // The directory pins one sorted interval, including after a relocation.
    // Check the actual path too, so a mismatched interval cannot bind a cursor
    // to a declaration at the same line and column in a different file.
    Id declaration(Text path,const FileFacts& facts,Pos pos) const {
        if (facts.first>graph.size() || facts.count>graph.size()-facts.first)
            throw std::runtime_error("invalid trace location range");
        Id first=facts.first,last=first+facts.count;
        while (first<last) {
            auto mid=first+(last-first)/2;
            auto id=graph.location(mid);
            if (id<facts.first || id-facts.first>=facts.count)
                throw std::runtime_error("invalid trace location");
            auto node=graph.node(id);
            Pos here{node.line,node.column};
            if (here==pos) {
                if (graph.text(node.file)!=path) throw std::runtime_error("trace file mismatch");
                return id;
            }
            if (here<pos) first=mid+1;
            else last=mid;
        }
        throw std::invalid_argument("unknown node");
    }

public:
    explicit Lookup(Source& input):source(input),graph(input.graph()) {}

    // Only consult the pinned declaration unit for implicit construction.
    // A class name elsewhere in the snapshot is insufficient evidence.
    const FileFacts& unit(Id owner) {
        return file(graph.text(graph.node(owner).file));
    }

    // Resolve one declaration lazily for a constructor/member candidate.
    Id sibling(Id owner,const FileFacts& facts,const Method& method) {
        if (method.snapshotNode==none)
            method.snapshotNode=declaration(graph.text(graph.node(owner).file),facts,method.pos);
        methods.emplace(method.snapshotNode,&method);
        return method.snapshotNode;
    }

    // Pin distinct files once. Validate the point syntax before calling a
    // provider, then let seed() resolve individual positions in input order.
    void prepare(const std::vector<std::string>& points) {
        if (points.size()<2) return;
        std::vector<Text> paths;
        for (Text path:points) {
            component(path);
            component(path);
            if (files.try_emplace(std::string(path)).second) paths.push_back(path);
        }
        auto pins=source.load_roots(paths);
        for (size_t i=0;i<paths.size();++i)
            files.at(std::string(paths[i]))=std::move(pins[i]);
    }

    // Match the identifier token at the exact incoming site. A method can
    // contain thousands of invocations, including nested calls on one line.
    const Invocation* invocation(Id owner,Pos pos) {
        auto m=method(owner);
        if (!m) return nullptr;
        auto& sourceFile=file(graph.text(graph.node(owner).file));
        auto& points=sourceFile.points;
        auto it=std::lower_bound(points.begin(),points.end(),pos,
            [](const Cursor& c,Pos p){return c.pos<p;});
        for (;it!=points.end() && it->pos==pos;++it) {
            if (&sourceFile.methods[it->method]!=m) continue;
            auto call=m->values[it->value].resultOf;
            if (call!=none) return &m->calls[call];
        }
        return nullptr;
    }

    // A cursor can land anywhere inside the original UTF-16 identifier range.
    Key seed(Text path) {
        Id column=component(path),line=component(path);
        if (!path.ends_with(".cs")) throw std::invalid_argument("trace requires a C# point");
        auto& facts=file(path);
        auto& points=facts.points;
        auto it=std::upper_bound(points.begin(),points.end(),Pos{line,column},
            [](Pos p,const Cursor& c){return p<c.pos;});
        constexpr auto error="no traceable value at point";
        if (it==points.begin()) throw std::invalid_argument(error);
        --it;
        while (it!=points.begin() && it[-1].pos==it->pos) --it;
        auto& m=facts.methods[it->method];
        auto& v=m.values[it->value];
        if (v.pos.line!=line || column-v.pos.column>=v.width) throw std::invalid_argument(error);
        // Only retain a successful lookup in this serialized session.
        if (m.snapshotNode==none) m.snapshotNode=declaration(path,facts,m.pos);
        auto id=m.snapshotNode;
        methods.emplace(id,&m);
        return {id,it->value};
    }

    // Missing declaration coordinates (e.g. synthetic dispatch targets)
    // never fall back to an unrelated method with the same name.
    const Method* method(Id owner) {
        if (auto it=methods.find(owner);it!=methods.end()) return it->second;
        auto node=graph.node(owner);
        auto path=graph.text(node.file);
        if (!path.ends_with(".cs")) return nullptr;
        auto& facts=file(path);
        auto& owners=facts.owners;
        Pos pos{node.line,node.column};
        auto it=std::lower_bound(owners.begin(),owners.end(),pos,
            [](const Cursor& c,Pos p){return c.pos<p;});
        auto m=it!=owners.end() && it->pos==pos?&facts.methods[it->method]:nullptr;
        methods.emplace(owner,m);
        return m;
    }
};
}
