#include "motifs_chain_index.hpp"
#include <map>
#include <numeric>
#include <optional>
#include <ostream>

namespace ct::motif {
namespace {
// Build reverse Lean proof rows. Keeping intermediates of equal outdegree
// together lets the chain scan discard counts after each target-degree block.
Uses proof_reverse(const Uses& uses) {
    Uses reverse;
    reverse.offsets.resize(uses.kinds.size()+1);
    for (Id id=0;id<uses.kinds.size();++id) {
        if (uses.kinds[id]!=theorem) continue;
        for (Id target:uses.row(id))
            if (uses.kinds[target]==theorem || uses.kinds[target]==axiom)
                ++reverse.offsets[target+1];
    }
    std::partial_sum(reverse.offsets.begin(),reverse.offsets.end(),reverse.offsets.begin());
    auto next=reverse.offsets;
    reverse.targets.resize(next.back());
    for (Id id=0;id<uses.kinds.size();++id) {
        if (uses.kinds[id]!=theorem) continue;
        for (Id target:uses.row(id))
            if (uses.kinds[target]==theorem || uses.kinds[target]==axiom)
                reverse.targets[next[target]++]=id;
    }
    for (Id id=0;id<uses.kinds.size();++id) {
        auto first=reverse.targets.begin()+reverse.offsets[id];
        auto end=reverse.targets.begin()+reverse.offsets[id+1];
        std::sort(first,end,[&](Id a,Id b) {
            return std::pair(uses.row(a).size(),a)<std::pair(uses.row(b).size(),b);
        });
    }
    return reverse;
}

// A single dense target must not consume the whole search budget. A level
// retains only the current degree suffix and its outgoing transitions.
constexpr size_t maxLevelProbes=1000000,maxFrontierStates=131072;
enum class Status { complete,limited,exhausted,overflow };

// Keep a second possible source through the first intermediate until two
// qualifying paths are seen. The two-hop traversal and probe order are stable.
struct ChainBucket {
    ChainGroup group;
    Path alternative{unknown};

    // Accept the next path in predecessor order for the two-hop report.
    void accept(const Path& path,Id target) {
        ++group.count;
        if (group.second[0]!=unknown) return;
        if (group.count==1) {
            group.first=path;
            group.target=target;
        } else if (path[1]==group.first[1]) {
            if (path[0]!=group.first[0]) alternative=path;
        } else if (path[0]!=group.first[0] || alternative[0]!=unknown) {
            if (path[0]==group.first[0]) group.first=alternative;
            group.second=path;
        }
    }
};

// Scan one two-hop target, flushing even the last partially read block.
Status two_hops(const Uses& uses,const Uses& reverse,Id target,Budget& budget,
                Chains& result,size_t limit) {
    auto vias=reverse.row(target);
    size_t at=0;
    while (at<vias.size()) {
        auto degree=uses.row(vias[at]).size();
        std::map<size_t,ChainBucket> buckets;
        bool exhausted=false;
        while (at<vias.size() && uses.row(vias[at]).size()==degree && !exhausted) {
            Id via=vias[at++];
            for (Id source:reverse.row(via)) {
                if (!budget.take()) {
                    exhausted=true;
                    break;
                }
                if (source==target) continue;
                ++result.candidates;
                buckets[uses.row(source).size()].accept({source,via},target);
            }
        }
        for (auto& [key,bucket]:buckets)
            if (bucket.group.second[0]!=unknown) result.add(bucket.group,limit);
        if (exhausted) return Status::exhausted;
    }
    return Status::complete;
}

// Bound all multiplicities. If a sum cannot be represented, retain only
// already counted complete degree classes and make the loss explicit.
bool accumulate(size_t& total,size_t value) {
    if (value>SIZE_MAX-total) return false;
    total+=value;
    return true;
}

// The original reverse scan used ascending IDs at equal degrees. Preserve
// that witness order across merges, including the last alternative source.
bool earlier(const Path& a,const Path& b) {
    return std::lexicographical_compare(a.rbegin(),a.rend(),b.rbegin(),b.rend());
}

struct Suffix {
    Path first{},last{},other{};
    size_t count=1;

    // Unite paths with the same legal continuations. Hold the first and
    // last paths through the lowest via, plus the first through another.
    bool merge(const Suffix& value,size_t via) {
        if (!accumulate(count,value.count)) return false;
        if (first[via]>value.first[via]) {
            other=earlier(value.other,first) ? value.other : first;
            first=value.first;
            last=value.last;
        } else if (first[via]<value.first[via]) {
            if (earlier(value.first,other)) other=value.first;
        } else {
            if (earlier(value.first,first)) first=value.first;
            if (earlier(last,value.last)) last=value.last;
            if (earlier(value.other,other)) other=value.other;
        }
        return true;
    }

    // Prepend one common vertex to all retained examples.
    void prepend(size_t pos,Id id) {
        first[pos]=last[pos]=other[pos]=id;
    }
};

// Memoize counts only when no earlier suffix vertex belongs to this SCC.
// A bounded direct-mapped cache checks both vertex and length on every hit.
// Evictions can only cause recomputation.
struct Memo {
    Id id=unknown;
    Id length=0;
    size_t count=0;
};

struct Step {
    Id degree,id,parent;
    auto operator<=>(const Step&) const =default;
};

struct Level {
    std::vector<Step> steps;
    std::vector<Suffix> states;
};

// Each recursive level represents one fixed suffix of the degree vector.
// Distinct vectors use disjoint branches, so a completed leaf is a whole
// group. Only a depth-bounded stack of reusable frontiers is needed.
struct DeepSearch {
    const Uses& uses;
    const Uses& reverse;
    Chains& result;
    Budget& budget;
    size_t limit,via;
    ChainIndex index{uses,reverse};
    std::vector<Memo> cache=std::vector<Memo>(std::min<size_t>(1u<<20,reverse.targets.size()+1));
    std::array<Level,maxMotifDepth> levels{};
    Id target=unknown;
    std::array<size_t,maxMotifDepth> probes{};
    Status status=Status::complete;

    // Charge individual reverse edge attempts, including rejected cycles.
    bool probe(size_t pos) {
        if (probes[pos]==maxLevelProbes) status=Status::limited;
        else if (!budget.take()) status=Status::exhausted;
        else ++probes[pos];
        return status==Status::complete;
    }

    // A transition to another SCC discards the previous forbidden set.
    bool fresh(const Path& path,size_t pos) const {
        Id next=pos==via ? target : path[pos+1];
        return index.component[path[pos]]!=index.component[next];
    }

    // The suffix includes the terminal, which cannot be a source either.
    bool repeated(Id id,const Path& path,size_t pos) const {
        if (index.component[id]!=index.component[path[pos]]) return false;
        if (id==target) return true;
        for (size_t i=pos;i<=via;++i)
            if (path[i]==id) return true;
        return false;
    }

    // Once every path uses the same via, no group can result. Count only
    // legal completions, memoizing the shared subproblems across targets.
    size_t completions(Path& path,size_t pos) {
        Id id=path[pos];
        bool reusable=fresh(path,pos);
        // At a fresh component every final edge is legal. Read the row
        // length directly instead of probing all of its source vertices.
        if (reusable && pos==1) return reverse.row(id).size();
        auto& memo=cache[(size_t(id)*31+pos)%cache.size()];
        if (reusable && memo.id==id && memo.length==pos) return memo.count;
        size_t count=0;
        for (Id source:reverse.row(id)) {
            if (!probe(pos)) return 0;
            if (index.height[source]<pos-1 || repeated(source,path,pos)) continue;
            path[pos-1]=source;
            size_t n=pos==1 ? 1 : completions(path,pos-1);
            if (status!=Status::complete) return 0;
            if (!accumulate(count,n)) {
                status=Status::overflow;
                return 0;
            }
        }
        if (reusable) memo={id,Id(pos),count};
        return count;
    }

    // A pruned degree suffix still contributes to the candidate path total.
    void count_only(std::vector<Suffix>& states,size_t pos) {
        for (auto& state:states) {
            size_t n=completions(state.first,pos);
            if (status!=Status::complete) return;
            if (n>(SIZE_MAX-result.candidates)/state.count) {
                status=Status::overflow;
                return;
            }
            result.candidates+=state.count*n;
        }
    }

    // Build transitions before the next degree split. All stored witnesses
    // of a merged state have exactly the same forbidden vertices in this SCC.
    void expand(const std::vector<Suffix>& states,size_t pos) {
        auto& steps=levels[pos-1].steps;
        steps.clear();
        for (Id i=0;i<states.size();++i) {
            const auto& path=states[i].first;
            for (Id id:reverse.row(path[pos])) {
                if (!probe(pos)) return;
                if (index.height[id]<pos-1 || repeated(id,path,pos)) continue;
                if (steps.size()==maxFrontierStates) {
                    status=Status::limited;
                    return;
                }
                steps.push_back({Id(uses.row(id).size()),id,i});
            }
        }
        std::sort(steps.begin(),steps.end());
    }

    // Within one degree, merge equal endpoints only on entry to a new SCC.
    // Inside a component retain each history separately for cycle checks.
    void combine(const std::vector<Suffix>& parents,std::span<const Step> steps,size_t pos) {
        auto& states=levels[pos].states;
        states.clear();
        Id merged=unknown;
        size_t slot=0;
        for (auto step:steps) {
            auto next=parents[step.parent];
            next.prepend(pos,step.id);
            if (fresh(next.first,pos)) {
                if (merged==step.id) {
                    if (!states[slot].merge(next,via)) {
                        status=Status::overflow;
                        return;
                    }
                    continue;
                }
                merged=step.id;
                slot=states.size();
            }
            states.push_back(next);
        }
    }

    // Finish a complete degree vector. If the first source is repeated at
    // the second via, prefer the last different source at the first via.
    void finish(const std::vector<Suffix>& states) {
        ChainGroup group;
        group.target=target;
        group.first=states.front().first;
        for (const auto& state:states) {
            if (!accumulate(group.count,state.count)) {
                status=Status::overflow;
                return;
            }
            if (earlier(state.first,group.first)) group.first=state.first;
        }
        if (!accumulate(result.candidates,group.count)) {
            status=Status::overflow;
            return;
        }
        const Path* alternative=nullptr;
        for (const auto& state:states) {
            if (state.first[via]!=group.first[via] || state.first[0]==group.first[0]) continue;
            if (!alternative || earlier(*alternative,state.last)) alternative=&state.last;
        }
        const Path* second=nullptr;
        for (const auto& state:states) {
            auto& path=state.first[via]==group.first[via] ? state.other : state.first;
            if (path[via]==unknown || (path[0]==group.first[0] && !alternative)) continue;
            if (!second || earlier(path,*second)) second=&path;
        }
        if (!second) return;
        if ((*second)[0]==group.first[0]) group.first=*alternative;
        group.second=*second;
        result.add(group,limit);
    }

    // Split by the next degree only while two last intermediates remain.
    void visit(size_t pos) {
        auto& states=levels[pos].states;
        if (pos==0) return finish(states);
        Id first=states.front().first[via];
        bool single=true;
        for (const auto& state:states)
            if (state.other[via]!=unknown || state.first[via]!=first) {
                single=false;
                break;
            }
        if (single) return count_only(states,pos);
        expand(states,pos);
        auto& steps=levels[pos-1].steps;
        for (size_t at=0;at<steps.size() && status==Status::complete;) {
            size_t end=at+1;
            while (end<steps.size() && steps[end].degree==steps[at].degree) ++end;
            combine(states,std::span(steps).subspan(at,end-at),pos-1);
            if (status==Status::complete) visit(pos-1);
            at=end;
        }
    }

    // Read each equal-degree block of the final predecessors exactly once.
    Status run(Id terminal) {
        probes.fill(0);
        status=Status::complete;
        target=terminal;
        auto row=reverse.row(target);
        auto& states=levels[via].states;
        for (size_t at=0;at<row.size() && status==Status::complete;) {
            auto degree=uses.row(row[at]).size();
            states.clear();
            while (at<row.size() && uses.row(row[at]).size()==degree) {
                Id id=row[at++];
                if (index.height[id]<via) continue;
                if (states.size()==maxFrontierStates) return Status::limited;
                Suffix state;
                state.first[via]=state.last[via]=id;
                state.other[via]=unknown;
                states.push_back(state);
            }
            if (!states.empty()) visit(via);
        }
        return status;
    }
};

// Write the chosen source and intermediates followed by the common terminal.
void write_path(std::ostream& out,const Snapshot& graph,const Path& path,Id target,size_t depth) {
    out << '[';
    for (size_t i=0;i<depth;++i) {
        write_node(out,graph,path[i]);
        out << ',';
    }
    write_node(out,graph,target);
    out << ']';
}
}

// Scan reverse trees independently. A local limit skips the rest of one
// target, while global exhaustion ends the whole search.
Chains find_chains(const Uses& uses,size_t limit,size_t depth,Budget& budget) {
    Chains result;
    auto reverse=proof_reverse(uses);
    for (Id id=0;id<uses.kinds.size();++id)
        if (reverse.row(id).size()>=2) ++result.targets;
    std::optional<DeepSearch> deep;
    if (depth>2 && result.targets) deep.emplace(uses,reverse,result,budget,limit,depth-1);
    for (Id target=0;target<uses.kinds.size();++target) {
        if (reverse.row(target).size()<2) continue;
        auto status=deep ? deep->run(target) : two_hops(uses,reverse,target,budget,result,limit);
        if (status==Status::complete) ++result.scanned;
        else {
            result.complete=false;
            if (status==Status::exhausted) break;
            ++result.limited;
            if (status==Status::overflow) result.overflow=true;
        }
    }
    return result;
}

// Write counters separately from the bounded sample. Two-hop reports retain
// the original fields. Deep reports expose all degrees in forward path order.
void write_chains(std::ostream& out,const Snapshot& graph,const Uses& uses,Chains& chains,size_t depth) {
    out << R"({"groups":)" << chains.groups << R"(,"paths":)" << chains.occurrences
        << R"(,"candidateTargets":)" << chains.targets << R"(,"scannedTargets":)" << chains.scanned
        << R"(,"candidatePaths":)" << chains.candidates;
    if (depth>2)
        out << R"(,"maxTargetProbes":)" << maxLevelProbes*(depth-1)
            << R"(,"maxLevelProbes":)" << maxLevelProbes
            << R"(,"maxFrontierStates":)" << maxFrontierStates
            << R"(,"countOverflow":)" << (chains.overflow?"true":"false")
            << R"(,"limitedTargets":)" << chains.limited;
    out << R"(,"complete":)" << (chains.complete?"true":"false")
        << R"(,"examplesTruncated":)" << (chains.groups>chains.examples.size()?"true":"false")
        << R"(,"examples":[)";
    std::sort(chains.examples.begin(),chains.examples.end(),Chains::better);
    bool first=true;
    for (auto& group:chains.examples) {
        if (!first) out << ',';
        first=false;
        out << R"({"pathCount":)" << group.count
            << R"(,"sourceDegree":)" << uses.row(group.first[0]).size();
        if (depth==2) out << R"(,"viaDegree":)" << uses.row(group.first[1]).size();
        else {
            out << R"(,"degrees":[)";
            for (size_t i=0;i<depth;++i) {
                if (i) out << ',';
                out << uses.row(group.first[i]).size();
            }
            out << ']';
        }
        out << R"(,"examples":[)";
        write_path(out,graph,group.first,group.target,depth);
        out << ',';
        write_path(out,graph,group.second,group.target,depth);
        out << "]}";
    }
    out << "]}";
}
}
