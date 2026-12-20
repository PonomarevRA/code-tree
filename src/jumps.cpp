#include "jumps.hpp"

namespace ct::structure {
// Intern each spelling within its procedure. Map iterators remain valid
// until finish(), even when a forward reference precedes its declaration.
Jumps::Table::iterator Jumps::target(size_t scope,Text name) {
    size_t charge=256+name.size();
    if (charge>budget) throw Exhausted{};
    budget-=charge;
    return labels.try_emplace(Key{scope,std::string(name)}).first;
}

// Keep only control sites and branch boundaries. Each scope has a separate
// fallthrough chain so nested functions cannot change their caller's path.
Id Jumps::append(size_t scope) {
    constexpr size_t charge=96;
    if (budget<charge) throw Exhausted{};
    budget-=charge;
    Id id=Id(flow.size());
    flow.emplace_back();
    auto& tail=tails.try_emplace(scope,module).first->second;
    if (tail!=module) flow[tail].next=id;
    tail=id;
    return id;
}

// A duplicate makes references ambiguous, including forward transfers.
void Jumps::label(size_t scope,Id parent,Point at,Text name,size_t begin,size_t end) {
    if (name.empty()) return;
    auto& label=target(scope,name)->second;
    label.duplicate=label.defined;
    label.defined=true;
    label.site={parent,at,append(scope)};
    label.begin=begin;
    label.end=end;
}

// Delay destination lookup until all labels are known. Conditional transfers
// also retain the route to the statement immediately following the jump.
void Jumps::go(size_t scope,Id parent,Point at,Text name,bool conditional,size_t token) {
    if (name.empty()) return;
    auto entry=target(scope,name);
    transfers.push_back({{parent,at,append(scope)},entry,token});
    if (!conditional) stop(scope);
}

// Pair the entry to an optional body with its continuation. A return in
// the body closes only the path that actually entered that body.
Id Jumps::branch(size_t scope) { return append(scope); }
void Jumps::join(size_t scope,Id guard) {
    if (guard==module) return;
    Id end=append(scope);
    flow.at(guard).alternate=end;
}

// The following site starts a disconnected chain until reached by a jump.
void Jumps::stop(size_t scope) {
    auto it=tails.find(scope);
    if (it!=tails.end()) it->second=module;
}

// Preserve a direct jump site even when no unique visible label exists.
// Only a successfully bound target participates in cycle detection.
void Jumps::resolve(Transfer& transfer) {
    auto& label=transfer.target->second;
    Text name=transfer.target->first.second;
    auto from=transfer.site;
    Id jump=tree.add(from.parent,from.point,"goto",name);
    if (jump==from.parent || !label.defined || label.duplicate ||
        transfer.token<label.begin || transfer.token>=label.end) return;
    auto to=label.site;
    if (label.id==module) {
        Id id=tree.add(to.parent,to.point,"label",name);
        if (id==to.parent) return;
        label.id=id;
    }
    transfer.id=jump;
    tree.transfer(jump,label.id,from.point,name,"jumps_to");
    flow[from.step].alternate=to.step;
}

// Kosaraju's two passes find all potential return paths in linear time.
// Both walks use explicit stacks to handle long runs of numbered lines.
std::vector<Id> Jumps::components() const {
    struct Arc { Id source,previous; };
    std::vector<Arc> reverse;
    std::vector<Id> head(flow.size(),module);
    for (Id i=0;i<flow.size();++i) {
        for (auto to:{flow[i].next,flow[i].alternate}) {
            if (to==module) continue;
            reverse.push_back({i,head[to]});
            head[to]=Id(reverse.size()-1);
        }
    }

    // Record postorder without following outgoing edges more than once.
    std::vector<unsigned char> state(flow.size());
    std::vector<Id> postorder,stack;
    for (Id root=0;root<flow.size();++root) {
        if (state[root]) continue;
        stack.push_back(root);
        while (!stack.empty()) {
            Id i=stack.back();
            if (state[i]==2) {
                postorder.push_back(i);
                stack.pop_back();
                continue;
            }
            Id to=state[i]++?flow[i].alternate:flow[i].next;
            if (to!=module && !state[to]) stack.push_back(to);
        }
    }

    // A reverse walk from each unassigned root visits exactly one component.
    std::vector<Id> group(flow.size(),module);
    while (!postorder.empty()) {
        auto root=postorder.back();
        postorder.pop_back();
        if (group[root]!=module) continue;
        group[root]=root;
        stack.push_back(root);
        while (!stack.empty()) {
            Id i=stack.back();
            stack.pop_back();
            for (auto arc=head[i];arc!=module;arc=reverse[arc].previous) {
                auto from=reverse[arc].source;
                if (group[from]!=module) continue;
                group[from]=root;
                stack.push_back(from);
            }
        }
    }
    return group;
}

// Summarize a cycle at its backward transfer. The lexical tree stays acyclic.
// Do not allocate the reverse graph for files with only forward exits.
void Jumps::finish() {
    bool backward=false;
    for (auto& transfer:transfers) {
        resolve(transfer);
        if (transfer.id!=module && transfer.target->second.site.step<transfer.site.step)
            backward=true;
    }
    if (!backward) return;
    auto group=components();
    for (const auto& transfer:transfers) {
        if (transfer.id==module) continue;
        const auto& label=transfer.target->second;
        Id from=transfer.site.step,to=label.site.step;
        if (to<from && group[from]==group[to])
            tree.transfer(label.id,transfer.id,label.site.point,transfer.target->first.second,"may_repeat");
    }
}
}
