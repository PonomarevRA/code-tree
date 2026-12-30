#include "insertion.hpp"
#include "format.hpp"

namespace ct {
namespace {
// Keep decoded overrides bounded even for a tiny corrupt archive.
template<class T>
void take(codec::Range& tail,std::vector<T>& out,size_t count) {
    auto rows=tail.take(count*sizeof(T));
    out.resize(count);
    rows.copy(out.data());
}

// Report all invalid dimensions as a corrupt directory before allocating rows.
void require(bool condition) {
    if (!condition) throw std::runtime_error("invalid insertion directory");
}
}

// All sizes are checked against both headers before any row can be read.
void Insertion::open(codec::Range& body,const Header& current) {
    require(body.size()>=sizeof(Footer));
    info=body.field<Footer>(body.size()-sizeof(Footer));
    auto& base=info.base;
    graph_format::validate(base);
    auto& n=info.method;
    require(base.version==graph_format::segmented && current.nodes==size_t(base.nodes)+1 &&
            current.sites==size_t(base.sites)+n.count && current.edges>=base.edges &&
            current.edges-base.edges<=n.count && info.nodes>1 &&
            info.first<=info.added && info.added<size_t(info.first)+info.nodes &&
            size_t(info.first)+info.nodes<=current.nodes &&
            info.firstSite<=n.first && size_t(n.first)+n.count<=size_t(info.firstSite)+info.sites &&
            size_t(info.firstSite)+info.sites<=current.sites &&
            info.targetCount<=n.count && info.incomingCount>=current.edges-base.edges &&
            info.incomingCount<=current.edges && current.metadata>=base.bytes);
    size_t size=sizeof(Footer)+size_t(info.nodes)*(sizeof(Point)+sizeof(Id))+
        size_t(info.sites)*sizeof(Point)+size_t(n.count)*sizeof(Call)+
        size_t(info.targetCount)*sizeof(Redirect)+size_t(info.incomingCount)*sizeof(Id)+
        current.bytes-base.bytes;
    require(size<=limit && size<=body.size());
    auto tail=body.drop(body.size()-size);
    body=body.slice(0,body.size()-size);
    baseSize=sizeof(Header)+body.size();
    take(tail,positions,info.nodes);
    take(tail,sorted,info.nodes);
    take(tail,coordinates,info.sites);
    take(tail,calls,n.count);
    take(tail,targets,info.targetCount);
    take(tail,incoming,info.incomingCount);
    pool.resize(current.bytes-base.bytes);
    tail.take(pool.size()).copy(pool.data());
    require(tail.size()==sizeof(Footer));
    require(text(current.metadata).size()+sizeof(Id)==current.bytes-current.metadata);
    require(!n.reverse && !n.incoming && n.line==positions.at(info.added-info.first).line &&
            n.column==positions.at(info.added-info.first).column);
    for (Id id:sorted) require(id>=info.first && id<info.first+info.nodes);
    Id bound=0;
    for (auto& c:calls) {
        require(c.source==info.added && (c.target==unknown || c.target<current.nodes));
        bound+=c.target!=unknown;
    }
    require(current.edges-base.edges==bound);
    for (auto& target:targets) require(target.target<current.nodes);
    for (Id id:incoming) require(id<current.sites);
}

// Reverse offsets of untouched targets still address the original table.
void Insertion::validate_slots(Id slots) const {
    size_t cursor=slots;
    Id last=unknown;
    for (auto& r:targets) {
        require((last==unknown || r.target>last) && r.offset==cursor && r.count);
        cursor+=r.count;
        last=r.target;
    }
    require(cursor<unknown && cursor==slots+incoming.size());
}

// Added strings live past the original pool, including the current metadata.
Text Insertion::text(Id offset) const {
    auto tail=codec::Range(pool).drop(offset-info.base.bytes);
    auto n=tail.field<Id>();
    return tail.slice(sizeof(Id),n).mapped();
}

// Shift the first site by caller order, including empty callers on either
// side of the insertion that share the very same physical site boundary.
Vertex Insertion::node(const Table<Vertex>& table,Id id) const {
    auto n=id==info.added?info.method:table[id-(id>info.added)];
    if (id>info.added) n.first+=info.method.count;
    if (id>=info.first && id-info.first<info.nodes) {
        auto p=positions[id-info.first];
        n.line=p.line;
        n.column=p.column;
    }
    auto it=std::lower_bound(targets.begin(),targets.end(),id,
        [](const Redirect& entry,Id key){return entry.target<key;});
    if (it!=targets.end() && it->target==id) {
        n.reverse=it->offset;
        n.incoming=it->count;
    }
    return n;
}

// Only the newly inserted calls carry logical endpoints on disk.
Call Insertion::call(const Table<Call>& table,Id id) const {
    auto& n=info.method;
    if (id>=n.first && id-n.first<n.count) return calls[id-n.first];
    auto c=table[id<n.first?id:id-n.count];
    c.source=move_node(c.source);
    c.target=move_node(c.target);
    if (id>=info.firstSite && id-info.firstSite<info.sites) {
        auto p=coordinates[id-info.firstSite];
        c.line=p.line;
        c.column=p.column;
    }
    return c;
}

// File order is fixed. Source order within the edited file may differ
// from declaration order (for instance the module anchor is emitted last).
Id Insertion::location(const Table<Id>& table,Id rank) const {
    if (rank<info.first) return table[rank];
    if (rank-info.first<info.nodes) return sorted[rank-info.first];
    return move_node(table[rank-1]);
}

// Redirected lists already hold current site numbers. Translate only the original slots.
Id Insertion::reverse(const Table<Id>& table,Id slots,Id offset) const {
    if (offset>=slots) return incoming.at(offset-slots);
    return move_site(table[offset]);
}
}
