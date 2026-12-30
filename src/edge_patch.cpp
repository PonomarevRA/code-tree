#include "graph/patch_pages.hpp"
#include "graph/reverse_segments.hpp"
#include <map>
#include <tuple>

namespace ct {
namespace {
using patch::Pages;

// Reverse buckets are sorted by forward site index. Search directly for
// the original site or the insertion point in the immutable source bucket.
size_t locate(const Snapshot& graph,Id target,Id site,bool removing) {
    Vertex node=graph.node(target);
    size_t first=node.reverse,end=first+node.incoming;
    if (end>graph.reverse_slots()) throw std::runtime_error("invalid incoming range");
    size_t last=end;
    while (first<last) {
        size_t mid=first+(last-first)/2;
        if (graph.incoming(Id(mid))<site) first=mid+1;
        else last=mid;
    }
    if (removing && (first==end || graph.incoming(Id(first))!=site))
        throw std::runtime_error("missing reverse edge");
    return first;
}

struct Move { Id target,site; bool remove; };

// Merge deletions and insertions in (target,site) order, even for consecutive
// empty buckets sharing an offset. Skip runs whose old and new positions match.
void reverse_edits(const Snapshot& graph,std::span<const Move> moves,size_t end,Pages<Id>& pages) {
    size_t source=0,destination=0;
    for (const auto& move:moves) {
        size_t position=locate(graph,move.target,move.site,move.remove);
        if (position<source) throw std::runtime_error("invalid reverse order");
        auto length=position-source;
        if (source!=destination) pages.copy(source,destination,length);
        source=position;
        destination+=length;
        if (move.remove) ++source;
        else pages.set(destination++,move.site);
    }
    if (source>end) throw std::runtime_error("reverse move outside segment");
    if (source!=destination) {
        // A reverse segment absorbs its net change locally. Clear any rows
        // leaving the live range so future cold builds compare byte for byte.
        pages.copy(source,destination,end-source);
        destination+=end-source;
        while (destination<end) pages.set(destination++,0);
    }
}

// Merge movements with degree changes before page encoding. Multiple sparse
// edits on the same page must not overwrite each other's replacement.
struct Revision {
    int64_t delta=0;
    Id line=0,column=0;
    Id first=unknown,count=0;
};

using Revisions=std::map<Id,Revision>;

// A moved site must leave its old range and enter a new one. Coordinate
// or degree changes alone do not authorize changing the source vertex.
bool moved_site(const Revisions& edits,Id index,Id from,Id to) {
    auto old=edits.find(from);
    auto next=edits.find(to);
    if (old==edits.end() || next==edits.end()) return false;
    const auto& before=old->second;
    const auto& after=next->second;
    if (before.first==unknown || after.first==unknown) return false;
    if (index>=before.first && index-before.first<before.count) return false;
    return index>=after.first && index-after.first<after.count;
}

// Only vertices between unbalanced changes or up to the end of their
// segment need new starts. Keep disjoint coordinate edits on the same page.
void degree_edits(Revisions::const_iterator first,Revisions::const_iterator last,
                  size_t stop,size_t limit,Pages<Vertex>& pages) {
    size_t cursor=0;
    int64_t shift=0;
    auto apply=[&](size_t target,Revision revision) {
        if (!shift) cursor=target;
        while (cursor<=target) {
            auto batch=pages.slice(cursor,target-cursor+1);
            for (auto& vertex:batch) {
                int64_t start=vertex.reverse+shift;
                int64_t count=vertex.incoming;
                if (cursor==target) {
                    count+=revision.delta;
                    if (revision.first!=unknown) {
                        vertex.first=revision.first;
                        vertex.count=revision.count;
                    }
                    if (revision.line) {
                        vertex.line=revision.line;
                        vertex.column=revision.column;
                    }
                }
                if (start<0 || count<0 || start+count>int64_t(limit))
                    throw std::runtime_error("invalid revised degree");
                vertex.reverse=Id(start);
                vertex.incoming=Id(count);
                ++cursor;
            }
        }
        shift+=revision.delta;
    };
    for (auto it=first;it!=last;++it) {
        const auto& revision=it->second;
        if (revision.delta || revision.line || revision.first!=unknown) apply(it->first,revision);
    }
    if (shift && cursor<stop) apply(stop-1,{});
}

// A class change would move every following segment. Ask the normal graph
// writer to lay it out again before any replacement is published.
bool fits(const Snapshot& graph,size_t first,size_t stop,size_t end,int64_t delta) {
    size_t start=graph.node(Id(first)).reverse;
    size_t limit=stop==graph.size() ? graph.reverse_slots() : graph.node(Id(stop)).reverse;
    if (start>end || end>limit || limit>graph.reverse_slots() ||
        start+reverse_segments::capacity(end-start)!=limit)
        throw std::runtime_error("invalid reverse segment bounds");
    auto count=int64_t(end-start)+delta;
    if (count<0) throw std::runtime_error("negative reverse count");
    return start+reverse_segments::capacity(size_t(count))==limit;
}

// Dense layouts form one segment. Segmented layouts jump directly between
// affected vertex pages, leaving compressed replacements pending until all
// edits sharing a physical reverse page have been merged.
bool patch_reverse(const Snapshot& graph,const Revisions& revisions,std::vector<Move>& moves,
                   Pages<Vertex>& degrees,Pages<Id>& backward) {
    std::sort(moves.begin(),moves.end(),[](const Move& a,const Move& b) {
        return std::tie(a.target,a.site)<std::tie(b.target,b.site);
    });
    std::span<const Move> pending=moves;
    auto next=revisions.begin();
    while (next!=revisions.end()) {
        auto first=next;
        size_t start=0,stop=graph.size(),end=graph.edges();
        if (graph.segmented()) {
            start=first->first-first->first%reverse_segments::targets;
            stop=std::min<size_t>(graph.size(),start+reverse_segments::targets);
            auto last=graph.node(Id(stop-1));
            end=size_t(last.reverse)+last.incoming;
        }
        int64_t delta=0;
        while (next!=revisions.end() && next->first<stop) {
            delta+=next->second.delta;
            ++next;
        }
        if (graph.segmented() && !fits(graph,start,stop,end,delta)) return false;
        if (!graph.segmented() && delta) throw std::logic_error("unbalanced degree changes");
        degree_edits(first,next,stop,size_t(int64_t(end)+delta),degrees);
        size_t count=0;
        while (count<pending.size() && pending[count].target<stop) ++count;
        reverse_edits(graph,pending.first(count),end,backward);
        pending=pending.subspan(count);
    }
    degrees.flush();
    backward.flush();
    return true;
}

// All declaration strings are interned before any calls. Require a declaration
// witness for both spellings so the edit cannot change string pool ordering.
bool retarget(const Snapshot& graph,const Edge& edge,Call& call) {
    if (call.source!=edge.source || !edge.site.line || !edge.site.column ||
        graph.text(call.reason)!=edge.site.reason) return false;
    if (call.target==unknown && edge.target==unknown) {
        // An unresolved site can move alongside a resolved site in the same body.
        if (graph.text(call.name)!=edge.site.name) return false;
    } else if (edge.target>=graph.size() || call.target>=graph.size()) return false;
    else if (graph.text(call.name)!=edge.site.name) {
        Id name=graph.node(edge.target).name;
        if (call.name!=graph.node(call.target).name || graph.text(name)!=edge.site.name) return false;
        call.name=name;
    }
    call.target=edge.target;
    call.line=edge.site.line;
    call.column=edge.site.column;
    return true;
}
}

// Plan against the pinned mapping, then publish only after every changed site
// has passed the fixed-shape checks. No resolver or global graph is recreated.
bool Snapshot::patch_calls(const fs::path& folder,const fs::path& previous,Text json,
                           const std::vector<CallPatch>& edits,PatchStats& stats,
                           const CoordinateEdits& editsByFile) const {
    if (!can_replace_metadata() || json.size()!=metadata().size()) return false;
    std::array<codec::Replacements,4> changed;
    Pages<Call> forward(calls_,sites(),changed[1]);
    Pages<Vertex> degrees(nodes_,size(),changed[0]);
    Pages<Id> backward(reverse_,reverse_slots(),changed[2]);
    Revisions deltas;
    Pages<Id> sorted(locations_,size(),changed[3]);
    for (auto [rank,id]:editsByFile.locations) {
        if (rank>=size() || id>=size()) return false;
        sorted.set(rank,id);
    }
    sorted.flush();
    for (auto position:editsByFile.positions) {
        if (position.id>=size() || !position.line || !position.column) return false;
        deltas[position.id]={0,position.line,position.column};
    }
    for (auto caller:editsByFile.callers) {
        if (caller.id>=size() || size_t(caller.first)+caller.count>sites()) return false;
        auto& revision=deltas[caller.id];
        revision.first=caller.first;
        revision.count=caller.count;
    }
    std::vector<Move> moves;
    std::vector<const CallPatch*> order;
    order.reserve(edits.size());
    for (const auto& edit:edits) order.push_back(&edit);
    std::sort(order.begin(),order.end(),[](auto a,auto b) { return a->index<b->index; });
    Id last=unknown;
    for (auto edit:order) {
        Id index=edit->index;
        if (index==last || index>=sites()) return false;
        last=index;
        auto row=call(index);
        Id old=row.target;
        if (row.source!=edit->replacement.source) {
            if (!moved_site(deltas,index,row.source,edit->replacement.source)) return false;
            row.source=edit->replacement.source;
        }
        if (!retarget(*this,edit->replacement,row)) return false;
        forward.set(index,row);
        if (old!=row.target) {
            --deltas[old].delta;
            ++deltas[row.target].delta;
            moves.push_back({old,index,true});
            moves.push_back({row.target,index,false});
        }
    }
    forward.flush();
    if (!patch_reverse(*this,deltas,moves,degrees,backward)) return false;
    stats=rewrite(folder,previous,json,changed);
    return true;
}
}
