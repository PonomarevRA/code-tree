#pragma once
#include "motifs_internal.hpp"
#include <bit>
#include <cstring>
#include <numeric>

namespace ct::motif::shape {
constexpr size_t maxFanout=6,maxNodes=64,maxOrders=4096;

// Breadth-first numbering keeps the direct targets in slots 1..degree.
// The root's row is implicit. Bit i-1 of parents[v] records an edge i -> v
// from a non-root vertex, including edges back to earlier levels.
struct Neighborhood {
    std::array<Id,maxNodes> ids{};
    std::array<uint64_t,maxNodes> parents{};
    std::array<uint8_t,maxNodes> distance{},outdegree{};
    size_t size=0,degree=0,edges=0;

    enum Status { ready,oversized,exhausted };

    // Expand each vertex strictly inside the radius exactly once, even in
    // cycles. The first discovery fixes its minimum distance from the root.
    Status collect(const Uses& uses,Id root,size_t depth,Budget& budget,std::span<uint8_t> slots) {
        auto direct=uses.row(root);
        if (direct.size()>maxFanout) return oversized;
        ids[0]=root;
        edges=degree=direct.size();
        size=degree+1;
        std::copy(direct.begin(),direct.end(),ids.begin()+1);
        std::fill_n(distance.begin()+1,degree,1);
        // One byte per graph vertex is shared across roots. Validate each
        // slot against this neighborhood so previous roots need no cleanup.
        for (size_t i=0;i<size;++i) slots[ids[i]]=uint8_t(i);
        for (size_t i=1;i<size && distance[i]<depth;++i) {
            auto row=uses.row(ids[i]);
            if (row.size()>=maxNodes) return oversized;
            outdegree[i]=uint8_t(row.size());
            for (Id target:row) {
                if (!budget.take()) return exhausted;
                size_t at=slots[target];
                if (at>=size || ids[at]!=target) {
                    if (size==maxNodes) return oversized;
                    at=size;
                    slots[target]=uint8_t(at);
                    distance[at]=distance[i]+1;
                    ids[size++]=target;
                }
                parents[at]|=uint64_t{1}<<(i-1);
                ++edges;
            }
        }
        return ready;
    }
};

using Order=std::array<uint8_t,maxNodes>;
using Label=std::pair<Id,uint64_t>;
using Key=std::vector<uint64_t>;

// Swapping equal refined colors is safe when all parents and all shared
// children are identical. Private sinks may travel with their parent since
// refinement already matched their kinds and multiplicities.
inline bool interchangeable(const Neighborhood& n,size_t a,size_t b) {
    if (n.parents[a]!=n.parents[b]) return false;
    auto left=uint64_t{1}<<(a-1),right=uint64_t{1}<<(b-1);
    for (size_t i=0;i<n.size;++i) {
        auto mask=n.parents[i];
        if (bool(mask&left)==bool(mask&right)) continue;
        if (i<=n.degree || n.outdegree[i] || !std::has_single_bit(mask)) return false;
    }
    return true;
}

// Each cell occupies [first, stop[first]) in the ordered partition. Splits
// keep old cells in place. A singleton chosen by the search stays fixed.
struct Partition {
    Order vertices{},stop{};

    // Sort only inside tied cells. Local indices break ties for repeatable
    // traversal, but never affect which vertices share a cell.
    template<class Compare>
    bool split(size_t size,Compare compare) {
        bool changed=false;
        for (size_t first=0;first<size;) {
            size_t last=stop[first];
            if (last>first+1) {
                std::sort(vertices.begin()+first,vertices.begin()+last,[&](auto a,auto b) {
                    auto cmp=compare(a,b);
                    return cmp<0 || (cmp==0 && a<b);
                });
                for (size_t i=first+1;i<last;++i) {
                    if (compare(vertices[i-1],vertices[i])==0) continue;
                    stop[first]=uint8_t(i);
                    first=i;
                    changed=true;
                }
                stop[first]=uint8_t(last);
            }
            first=last;
        }
        return changed;
    }

    // Distance keeps the root and the first layer ahead of every other
    // vertex. Two hops retain the original ordering by kind and outdegree.
    void initialize(const Uses& uses,const Neighborhood& n,bool deep) {
        std::array<uint64_t,maxNodes> tags;
        for (size_t i=0;i<n.size;++i) {
            auto kind=uses.kinds[n.ids[i]];
            auto incoming=deep ? std::popcount(n.parents[i]) : 0;
            tags[i]=(uint64_t(n.distance[i])<<48)|(uint64_t(kind)<<16)
                    |(uint64_t(n.outdegree[i])<<8)|incoming;
        }
        std::iota(vertices.begin(),vertices.begin()+n.size,0);
        stop[0]=uint8_t(n.size);
        split(n.size,[&](auto a,auto b) { return tags[a]<=>tags[b]; });
    }

    // Count both directions to every color exactly. The implicit root row
    // is already encoded by distance one. Once all senders are distinct,
    // ties among the remaining sinks can be resolved during encoding.
    void refine(const Neighborhood& n) {
        std::array<uint8_t,2*maxNodes*maxNodes> counts;
        while (true) {
            Order colors;
            size_t classes=0;
            bool tied=false;
            for (size_t i=0;i<n.size;i=stop[i]) {
                auto v=vertices[i];
                if (stop[i]>i+1 && (v<=n.degree || n.outdegree[v])) tied=true;
                for (size_t j=i;j<stop[i];++j) colors[vertices[j]]=uint8_t(classes);
                ++classes;
            }
            if (!tied) return;
            size_t stride=2*classes;
            std::fill_n(counts.begin(),n.size*stride,0);
            for (size_t v=0;v<n.size;++v) {
                for (auto bits=n.parents[v];bits;bits&=bits-1) {
                    size_t from=std::countr_zero(bits)+1;
                    ++counts[v*stride+colors[from]];
                    ++counts[from*stride+classes+colors[v]];
                }
            }
            bool changed=split(n.size,[&](auto a,auto b) {
                return std::memcmp(counts.data()+stride*a,counts.data()+stride*b,stride);
            });
            if (!changed) return;
        }
    }

    // Choose the first smallest unresolved cell. Permutations within a
    // fully interchangeable cell leave all complete certificates unchanged.
    size_t target(const Neighborhood& n,bool deep) const {
        size_t chosen=0,width=maxNodes+1;
        for (size_t i=1;i<n.size;i=stop[i]) {
            auto v=vertices[i];
            if (v>n.degree && !n.outdegree[v]) continue;
            if (stop[i]==i+1) continue;
            if (!deep) return i;
            if (stop[i]-i>=width) continue;
            for (size_t j=i+1;j<stop[i];++j) {
                if (interchangeable(n,v,vertices[j])) continue;
                chosen=i;
                width=stop[i]-i;
                break;
            }
        }
        return chosen;
    }

    // Move one vertex to a new singleton, preserving the order of the rest.
    void individualize(size_t first,size_t at) {
        std::rotate(vertices.begin()+first,vertices.begin()+at,vertices.begin()+at+1);
        stop[first+1]=stop[first];
        stop[first]=uint8_t(first+1);
    }
};

// Direct targets and other senders take the leading slots. Once their
// positions are fixed, kind and parent mask determine every remaining sink.
inline void encode(const Uses& uses,const Neighborhood& n,const Partition& cells,Order& order,Key& key) {
    Order position{};
    size_t end=1;
    for (size_t i=1;i<n.size;++i) {
        auto v=cells.vertices[i];
        if (v>n.degree && !n.outdegree[v]) continue;
        position[v]=uint8_t(end-1);
        order[end++]=v;
    }
    size_t sink=end;
    std::array<Label,maxNodes> labels;
    for (size_t i=0;i<n.size;++i) {
        if (i>n.degree && !n.outdegree[i]) order[sink++]=uint8_t(i);
        uint64_t mask=0;
        for (auto bits=n.parents[i];bits;bits&=bits-1) {
            size_t source=std::countr_zero(bits)+1;
            mask|=uint64_t{1}<<position[source];
        }
        labels[i]={uses.kinds[n.ids[i]],mask};
    }
    std::sort(order.begin()+end,order.begin()+n.size,[&](auto a,auto b) {
        if (labels[a]!=labels[b]) return labels[a]<labels[b];
        return n.ids[a]<n.ids[b];
    });

    // The prefix fixes the number of possible senders and hence the width
    // per label. Up to 32 non-root senders fit a kind and mask in one word.
    bool wide=end-1>32;
    key.resize(1+n.size*(wide ? 2 : 1));
    key[0]=(n.degree<<8)|end;
    size_t at=1;
    for (size_t i=0;i<n.size;++i) {
        auto [kind,mask]=labels[order[i]];
        if (wide) {
            key[at++]=kind;
            key[at++]=mask;
        } else key[at++]=(uint64_t(kind)<<32)|mask;
    }
}

// Two identical full encodings certify an automorphism. Its action is on
// local BFS indices, including index 0 (unlike the compact parent masks).
struct Symmetry {
    Order image{};
    uint64_t moved=0;

    Symmetry(const Order& from,const Order& to,size_t size) {
        for (size_t i=0;i<size;++i) {
            image[from[i]]=to[i];
            if (from[i]!=to[i]) moved|=uint64_t{1}<<from[i];
        }
    }
};

struct Canonical {
    const Uses& uses;
    const Neighborhood& n;
    Budget& budget;
    bool deep;
    Key best{},trial{};
    Order order{};
    size_t checked=0;
    std::vector<Symmetry> symmetries{};
    uint64_t equivalent=0;

    enum Status { ready,limited,exhausted };

    // Charge a complete order only when actually reached in a deep search.
    // On exhaustion the caller discards this entire root, including best.
    Status accept(const Partition& cells) {
        if (checked==maxOrders) return limited;
        if (deep && !budget.take()) return exhausted;
        if (++checked==1) {
            encode(uses,n,cells,order,best);
            return ready;
        }
        Order candidate{};
        encode(uses,n,cells,candidate,trial);
        if (trial<best) {
            best.swap(trial);
            order=candidate;
        } else if (trial==best) {
            Symmetry symmetry(order,candidate,n.size);
            equivalent=symmetry.moved;
            if (symmetries.size()<maxNodes) symmetries.push_back(symmetry);
        }
        return ready;
    }

    // A symmetry fixing every earlier choice carries a whole branch to
    // another at the same node. Close the orbit under these known maps.
    bool covered(uint64_t orbit,uint64_t fixed,uint64_t visited) const {
        uint64_t previous;
        do {
            previous=orbit;
            for (const auto& symmetry:symmetries) {
                if (symmetry.moved&fixed) continue;
                for (auto bits=orbit&symmetry.moved;bits;bits&=bits-1) {
                    auto v=std::countr_zero(bits);
                    orbit|=uint64_t{1}<<symmetry.image[v];
                }
                if (orbit&visited) return true;
            }
        } while (previous!=orbit);
        return false;
    }

    // Individualization creates at least one new cell on every descent.
    // Re-refining can settle many other cells, including entire cycles.
    Status visit(Partition& cells,uint64_t fixed) {
        if (deep) cells.refine(n);
        auto first=cells.target(n,deep);
        if (!first) return accept(cells);
        uint64_t visited=0;
        for (size_t at=first;at<cells.stop[first];++at) {
            uint64_t bit=uint64_t{1}<<cells.vertices[at];
            if (visited && covered(bit,fixed,visited)) continue;
            auto child=cells;
            child.individualize(first,at);
            auto status=visit(child,fixed|bit);
            if (status!=ready) return status;
            // An equal leaf maps an earlier completed branch onto this
            // one. Return to their first differing choice: all common
            // singleton positions are fixed by that automorphism.
            if (equivalent&fixed) return ready;
            equivalent=0;
            visited|=bit;
        }
        return ready;
    }

    // Keep the original depth-two budget and partial-report boundary.
    // The entire block costs at most 6!, even if symmetries avoid work.
    Status run() {
        Partition cells;
        cells.initialize(uses,n,deep);
        if (!deep) {
            size_t cost=1;
            for (size_t i=1;i<=n.degree;i=cells.stop[i])
                for (size_t j=i+1;j<cells.stop[i];++j) cost*=j-i+1;
            size_t available=budget.limit-budget.probes;
            budget.probes+=std::min(cost,available);
            if (available<cost) return exhausted;
        }
        return visit(cells,0);
    }
};
}
