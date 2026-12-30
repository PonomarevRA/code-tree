#include "insertion.hpp"
#include "format.hpp"
#include "../archive_session.hpp"
#include <map>
#include <numeric>

namespace ct {
namespace {
// Same byte order and rolling checksum as the base CTG.
Id extend(Id value,Text bytes) {
    for (unsigned char c:bytes) value=(value^c)*16777619u;
    return value;
}

template<class T>
Text record(const T& row) {
    return {reinterpret_cast<const char*>(&row),sizeof(T)};
}

// Accept a single distinct declaration between two unchanged runs. Requiring
// a unique method name also excludes ambiguous occurrence-order matches.
bool find_method(Insertion& delta,const Snapshot& base,Id first,const Graph& file) {
    auto& d=delta.info;
    auto fileId=base.node(first).file;
    d.first=first;
    d.nodes=Id(file.nodes.size());
    d.firstSite=base.node(first).first;
    d.added=unknown;
    Id prior=first;
    for (const auto& node:file.nodes) {
        delta.positions.push_back({node.line,node.column});
        if (base.text(fileId)!=node.file) return false;
        if (prior<first+d.nodes-1) {
            auto old=base.node(prior);
            if (fileId!=old.file) return false;
            if (base.text(old.name)==node.name && base.text(old.kind)==node.kind &&
                base.text(old.signature)==node.signature && base.text(old.provider)==node.provider) {
                ++prior;
                continue;
            }
        }
        if (d.added!=unknown || node.kind!="method") return false;
        d.added=prior;
        d.method.file=fileId;
        d.method.first=prior==base.size()?base.sites():base.node(prior).first;
    }
    if (d.added==unknown) return false;
    for (Id i=0;i<d.nodes;++i) {
        if (first+i!=d.added && file.nodes[i].name==file.nodes[d.added-first].name)
            return false;
    }
    // The old and new location slices must cover exactly this file.
    if (first && base.node(first-1).file==fileId) return false;
    if (prior<base.size() && base.node(prior).file==fileId) return false;
    delta.sorted.resize(d.nodes);
    std::iota(delta.sorted.begin(),delta.sorted.end(),first);
    auto key=[&](Id id) {
        auto& n=delta.positions[id-first];
        return std::pair(n.line,n.column);
    };
    std::sort(delta.sorted.begin(),delta.sorted.end(),[&](Id a,Id b){ return key(a)<key(b); });
    for (Id i=1;i<d.nodes;++i)
        if (key(delta.sorted[i-1])==key(delta.sorted[i])) return false;
    return true;
}

// Merge new sites only into their destination lists. No old reverse slot
// is moved, even when the method points at itself or repeats a call.
bool add_incoming(Insertion& delta,const Snapshot& base) {
    auto& d=delta.info;
    std::map<Id,std::vector<Id>> groups;
    for (Id i=0;i<delta.calls.size();++i) {
        auto& c=delta.calls[i];
        if (c.target!=unknown) groups[c.target].push_back(d.method.first+i);
    }
    for (auto& [target,refs]:groups) {
        auto offset=base.reverse_slots()+delta.incoming.size();
        Id count=Id(refs.size());
        if (target!=d.added) {
            auto old=base.node(target-(target>d.added));
            if (size_t(old.incoming)+delta.incoming.size()>65536) return false;
            count+=old.incoming;
            for (Id i=0;i<old.incoming;++i)
                delta.incoming.push_back(delta.move_site(base.incoming(old.reverse+i)));
        }
        if (offset+count>=unknown) return false;
        auto split=delta.incoming.size();
        delta.incoming.insert(delta.incoming.end(),refs.begin(),refs.end());
        auto end=delta.incoming.end();
        std::inplace_merge(end-count,delta.incoming.begin()+split,end);
        delta.targets.push_back({target,Id(offset),count});
    }
    d.targetCount=Id(delta.targets.size());
    d.incomingCount=Id(delta.incoming.size());
    return true;
}

// Store each new field as a length-prefixed string in the extended pool.
Id append(std::string& pool,Id base,Text field) {
    Id offset=base+Id(pool.size());
    pool.append(record(Id(field.size())));
    pool.append(field);
    return offset;
}

// Replay local edges in the exact same order as the streaming writer.
// Existing calls must keep every field other than their source positions.
bool collect_sites(Insertion& delta,const Snapshot& base,const Graph& file) {
    auto& d=delta.info;
    std::vector<std::vector<const Edge*>> bySource(d.nodes);
    for (auto& e:file.edges) {
        if (e.target>base.size()) return false;
        bySource.at(e.source).push_back(&e);
    }
    for (Id i=0;i<d.nodes;++i) {
        auto& n=file.nodes[i];
        Id id=d.first+i;
        bool fresh=id==d.added;
        auto prior=fresh?Vertex{}:base.node(id-(id>d.added));
        if (!fresh && prior.count!=bySource[i].size()+n.unresolved.size()) return false;
        Id next=prior.first;
        auto site=[&](Id target,const Site& s) {
            delta.coordinates.push_back({s.line,s.column});
            if (fresh) {
                if (delta.pool.size()+s.name.size()+s.reason.size()>Insertion::limit/2) return false;
                delta.calls.push_back({id,target,s.line,s.column,
                    append(delta.pool,d.base.bytes,s.name),append(delta.pool,d.base.bytes,s.reason)});
                return true;
            }
            auto old=base.call(next++);
            return delta.move_node(old.target)==target && base.text(old.name)==s.name &&
                   base.text(old.reason)==s.reason;
        };
        for (auto e:bySource[i]) if (!site(e->target,e->site)) return false;
        for (auto& s:n.unresolved) if (!site(unknown,s)) return false;
    }
    d.sites=Id(delta.coordinates.size());
    d.method.count=Id(delta.calls.size());
    return size_t(base.sites())+delta.calls.size()<unknown;
}
}

// Small graphs are cheaper to repack. Bound both decoded scratch and the
// committed delta. A second structural edit first returns to canonical form.
bool Insertion::prepare(const Snapshot& base,Id first,const Graph& file) {
    std::memcpy(&info.base,base.encoded_header().data(),sizeof(Header));
    if (info.base.version!=graph_format::segmented || base.size()<4096 ||
        file.nodes.size()<2 || file.nodes.size()>8192 || first>=base.size() ||
        file.nodes.size()-1>base.size()-first || info.base.bytes>unknown-limit) return false;
    size_t count=file.edges.size();
    for (auto& n:file.nodes) count+=n.unresolved.size();
    if (count>16384 || !find_method(*this,base,first,file)) return false;
    auto& n=file.nodes[info.added-first];
    if (n.name.size()+n.signature.size()+n.provider.size()>limit/4) return false;
    auto& m=info.method;
    m.line=n.line;
    m.column=n.column;
    m.name=append(pool,info.base.bytes,n.name);
    m.kind=append(pool,info.base.bytes,n.kind);
    m.signature=append(pool,info.base.bytes,n.signature);
    m.provider=append(pool,info.base.bytes,n.provider);
    return collect_sites(*this,base,file) && add_incoming(*this,base);
}

// A standalone generation retains the verified base body byte for byte.
// The previous FNV state already covers that prefix. No graph-wide decode,
// re-encoding or reference to a mutable predecessor is required.
bool Insertion::write(const Snapshot& base,const fs::path& folder,const fs::path& previous,
                      const Metadata& meta,WriteStats& result) {
    auto header=info.base;
    header.version=graph_format::inserted;
    ++header.nodes;
    header.sites+=info.method.count;
    for (auto& site:calls) header.edges+=site.target!=unknown;
    auto json=meta({header.nodes,header.edges,header.sites-header.edges});
    // The remaining half of the tail is reserved for bounded numeric rows.
    if (pool.size()+json.size()+sizeof(Id)>limit/2) return false;
    header.metadata=append(pool,info.base.bytes,json);
    header.meta_check=extend(2166136261u,json);
    header.bytes=info.base.bytes+Id(pool.size());
    if (!ArchiveSession::writing(folder) && !fs::create_directory(folder))
        throw std::runtime_error("output exists");
    BlockWriter output(folder/"graph.ctg",previous/"graph.ctg");
    base.range().visit([&](Text bytes){ output.write(bytes.data(),bytes.size()); });
    size_t size=0;
    auto emit=[&](Text bytes) {
        size+=bytes.size();
        if (size>limit) throw std::length_error("oversized insertion");
        header.body_check=extend(header.body_check,bytes);
        if (!bytes.empty()) output.write(bytes.data(),bytes.size());
    };
    auto rows=[&](const auto& values) {
        if (!values.empty()) emit({reinterpret_cast<const char*>(values.data()),values.size()*sizeof(values[0])});
    };
    rows(positions);
    rows(sorted);
    rows(coordinates);
    rows(calls);
    rows(targets);
    rows(incoming);
    emit(pool);
    emit(record(info));
    result=output.finish(record(header));
    return true;
}

// An exact inverse edit must restore the physical rows of this file, not
// just its old node count. Check all sites, including unresolved positions.
bool Insertion::matches_base(const Snapshot& graph,Id first,const Graph& file) const {
    if (first!=info.first || file.nodes.size()+1!=info.nodes) return false;
    std::vector<Id> used(file.nodes.size());
    for (Id i=0;i<file.nodes.size();++i) {
        auto old=graph.nodes_[first+i];
        auto& n=file.nodes[i];
        if (n.line!=old.line || n.column!=old.column || graph.text(old.file)!=n.file ||
            graph.text(old.name)!=n.name || graph.text(old.kind)!=n.kind ||
            graph.text(old.provider)!=n.provider || graph.text(old.signature)!=n.signature)
            return false;
    }
    auto match=[&](Id i,Id target,const Site& site) {
        auto row=graph.nodes_[first+i];
        if (used.at(i)>=row.count) return false;
        auto old=graph.calls_[row.first+used[i]++];
        return old.source==first+i && old.target==target && old.line==site.line &&
               old.column==site.column && graph.text(old.name)==site.name &&
               graph.text(old.reason)==site.reason;
    };
    for (auto& edge:file.edges)
        if (!match(edge.source,edge.target,edge.site)) return false;
    for (Id i=0;i<file.nodes.size();++i) {
        for (auto& site:file.nodes[i].unresolved)
            if (!match(i,unknown,site)) return false;
        if (used[i]!=graph.nodes_[first+i].count) return false;
    }
    return true;
}

// Never stack tails. Either publish one insertion, restore a verified
// predecessor, or leave the destination untouched for the streaming writer.
bool Insertion::publish(const Snapshot& base,Id first,const Graph& file,const fs::path& folder,
                        const fs::path& previous,const Metadata& meta,WriteStats& result) {
    if (!base.insertion) {
        Insertion delta;
        return delta.prepare(base,first,file) && delta.write(base,folder,previous,meta,result);
    }
    const auto& prior=*base.insertion;
    const auto& header=prior.info.base;
    auto json=meta({header.nodes,header.edges,header.sites-header.edges});
    if (base.pages_.text(header.metadata)!=json || !prior.matches_base(base,first,file))
        return false;
    if (!ArchiveSession::writing(folder) && !fs::create_directory(folder))
        throw std::runtime_error("output exists");
    BlockWriter output(folder/"graph.ctg",previous/"graph.ctg");
    base.range().slice(0,prior.baseSize).visit([&](Text bytes){ output.write(bytes.data(),bytes.size()); });
    result=output.finish(record(header));
    return true;
}
}
