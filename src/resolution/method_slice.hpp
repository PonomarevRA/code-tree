#pragma once
#include "dependencies.hpp"
#include "site_shift.hpp"
#include "typed_delta.hpp"

namespace ct::storage::resolution {
// These facts are already available during hydration. Compare exact records
// per caller, including source coordinates, overload arities and receiver
// chains. No source buffer or additional persistent index is needed.
class MethodSlice {
    struct Rows {
        std::vector<Text> lexical,accesses;
        bool operator==(const Rows&) const=default;
    };
    std::vector<bool> reuse;
    SiteShift shift;
    bool positions=false;
    bool sliced=false;

    // Stable exports and identical module records pin both successful imports
    // and ambiguous or absent imports. Only reuse a pure module anchor, never
    // a synthetic caller or an owner of syntax and hardware edges.
    void preserve_imports(const Snapshot& graph,Id base,Facts& facts,const std::vector<Rows>& rows) {
        if (facts.modules.empty() || facts.nodes.empty() || facts.nodes.back().kind!="module") return;
        if (!rows.back().lexical.empty() || !rows.back().accesses.empty()) return;
        auto anchor=graph.node(base+Id(facts.nodes.size()-1));
        if (graph.text(anchor.kind)!="module") return;
        for (Id i=0;i<anchor.count;++i)
            if (graph.text(graph.call(anchor.first+i).reason)!="imports") return;
        reuse.back()=true;
        facts.modules.clear();
    }


    // The caller has already checked module, type and lexical declarations.
    // Moved declarations or a changed call argument count require normal binding.
    bool columns_only(const Facts& old,const Facts& fresh,
                      const std::vector<Rows>& before,const std::vector<Rows>& after) {
        for (size_t i=0;i<before.size();++i) {
            auto& a=old.nodes[i];
            auto& b=fresh.nodes[i];
            if (a.line!=b.line || a.column!=b.column || a.kind!=b.kind ||
                a.name!=b.name || a.signature!=b.signature || a.provider!=b.provider) return false;
            if (!shift.match(before[i].lexical,after[i].lexical,false) ||
                !shift.match(before[i].accesses,after[i].accesses,true)) return false;
        }
        return shift.changed();
    }

    // Lexical and object resolution share a coordinate table. If callers
    // overlap, or a receiver refers into another caller, bind the entire file.
    static bool group(const Facts& facts,std::vector<Rows>& rows,std::vector<Id>* ranks=nullptr) {
        std::unordered_map<uint64_t,Id> owners;
        auto claim=[&](Id caller,Id line,Id column) {
            auto [it,inserted]=owners.emplace(objects::location(line,column),caller);
            return inserted || it->second==caller;
        };
        Reader refs{facts.references};
        while (!refs.empty()) {
            Text row=refs.data;
            Id caller=refs.number(),line=refs.number(),column=refs.number();
            refs.text();
            refs.text();
            refs.number();
            if (!claim(caller,line,column)) return false;
            rows.at(caller).lexical.push_back(row.substr(0,row.size()-refs.data.size()));
        }
        if (facts.objects.empty()) return true;
        Reader seq{facts.objects};
        seq.text();
        std::vector<Id> callers;
        while (!seq.empty()) {
            Text row=seq.data;
            auto access=objects::Access::load(seq);
            auto prev=access.receiver.previous;
            if (prev!=unknown && callers.at(prev)!=access.caller) return false;
            if (!claim(access.caller,access.line,access.column)) return false;
            if (ranks) ranks->push_back(Id(rows.at(access.caller).accesses.size()));
            rows.at(access.caller).accesses.push_back(row.substr(0,row.size()-seq.data.size()));
            callers.push_back(access.caller);
        }
        return true;
    }

    // A preceding method can change the global access index. group() proved
    // each receiver belongs to its caller, so its caller-local rank is exact.
    static bool same_body(const Rows& before,const Rows& after,const typed_delta::Edit& edit,
                          const std::vector<Id>& oldRanks,const std::vector<Id>& newRanks,
                          int64_t lines) {
        if (before.lexical.size()!=after.lexical.size() ||
            before.accesses.size()!=after.accesses.size()) return false;
        for (size_t i=0;i<before.lexical.size();++i) {
            Reader a{before.lexical[i]},b{after.lexical[i]};
            a.number();
            b.number();
            if (a.number()+lines!=b.number() || a.data!=b.data) return false;
            b.number(); // column
            if (edit.matches(b.text())) return false;
        }
        for (size_t i=0;i<before.accesses.size();++i) {
            Reader oldRow{before.accesses[i]},newRow{after.accesses[i]};
            auto a=objects::Access::load(oldRow),b=objects::Access::load(newRow);
            if (edit.matches(b.name) || a.owner!=edit.prior(b.owner) ||
                a.line+lines!=b.line || a.column!=b.column || a.flags!=b.flags ||
                a.arity!=b.arity || a.name!=b.name || a.receiver.key!=b.receiver.key ||
                a.receiver.mode!=b.receiver.mode) return false;
            auto x=a.receiver.previous,y=b.receiver.previous;
            if ((x==unknown)!=(y==unknown)) return false;
            if (x!=unknown && oldRanks.at(x)!=newRanks.at(y)) return false;
        }
        return true;
    }

    // All type declarations still participate. Only access rows have been
    // removed, so adjust indexes into their result vector in the same pass.
    void filter(Facts& facts,const std::vector<Rows>& rows) const {
        std::string lexical;
        for (Id id=0;id<rows.size();++id)
            if (!reuse[id]) for (auto row:rows[id].lexical) lexical.append(row);
        facts.references=std::move(lexical);
        if (facts.objects.empty()) return;
        Reader seq{facts.objects};
        Writer result;
        result.text(seq.text());
        std::vector<Id> indices;
        Id next=0;
        while (!seq.empty()) {
            auto access=objects::Access::load(seq);
            if (reuse[access.caller]) {
                indices.push_back(unknown);
                continue;
            }
            auto& prev=access.receiver.previous;
            if (prev!=unknown) prev=indices.at(prev);
            indices.push_back(next++);
            access.save(result);
        }
        facts.objects=std::move(result.data);
    }

public:
    // This path requires unchanged exports and exactly one changed file.
    // Limit transient comparisons on machine-generated or very wide files.
    size_t select(const Files::value_type& entry,Spool& spool,Facts& facts,bool allowShift) {
        const auto& [path,unit]=entry;
        constexpr size_t limit=1u<<20;
        if (!typed_provider(path) || !unit.priorFacts.size || unit.priorFacts.size>limit ||
            unit.slice.size>limit || !facts.hardware.empty() || unit.count>8192) return 0;
        auto old=unpack(path,spool.load(unit.priorFacts));
        if (old.nodes.size()!=facts.nodes.size() || !old.hardware.empty() ||
            old.declarations!=facts.declarations || old.modules!=facts.modules) return 0;
        if (old.objects.empty()!=facts.objects.empty()) return 0;
        if (!old.objects.empty() && Reader{old.objects}.text()!=Reader{facts.objects}.text()) return 0;
        std::vector<Rows> before(unit.count),after(unit.count);
        if (!group(old,before) || !group(facts,after)) return 0;
        positions=allowShift && columns_only(old,facts,before,after);
        reuse.resize(unit.count,positions);
        size_t kept=0;
        for (Id i=0;i<unit.count;++i) {
            const auto& n=facts.nodes[i];
            if (n.kind!="function" && n.kind!="method" && n.kind!="constructor") continue;
            if ((!positions && before[i]!=after[i]) || (after[i].lexical.empty() && after[i].accesses.empty())) continue;
            if (n.provider!=old.nodes[i].provider || n.kind!=old.nodes[i].kind ||
                n.name!=old.nodes[i].name || n.signature!=old.nodes[i].signature) continue;
            reuse[i]=true;
            ++kept;
        }
        if (kept && !positions) {
            if (allowShift) preserve_imports(*spool.graph,unit.old,facts,after);
            filter(facts,after);
            sliced=true;
        }
        return kept;
    }

    // The caller has proved a single changed member and equal surrounding
    // declarations. Never reuse a call to either spelling of that member.
    void select_moved(const Facts& old,Facts& facts,const typed_delta::Edit& edit) {
        std::vector<Rows> before(old.nodes.size()),after(facts.nodes.size());
        std::vector<Id> oldRanks,newRanks;
        if (!group(old,before,&oldRanks) || !group(facts,after,&newRanks)) return;
        reuse.resize(facts.nodes.size());
        for (Id id=0;id<facts.nodes.size();++id) {
            if (id==edit.added) continue;
            const auto& node=facts.nodes[id];
            if (node.kind!="function" && node.kind!="method" && node.kind!="constructor") continue;
            if (after[id].lexical.empty() && after[id].accesses.empty()) continue;
            auto prior=edit.prior(id);
            auto lines=int64_t(node.line)-old.nodes[prior].line;
            if (!same_body(before[prior],after[id],edit,oldRanks,newRanks,lines)) continue;
            reuse[id]=true;
            sliced=true;
        }
        if (sliced) filter(facts,after);
    }

    bool retained(Id id) const { return sliced && reuse.at(id); }

    bool only_positions() const { return positions; }

    // Only surviving call rows require lexical providers. An ES member slot
    // shares the posting of its owner. The typed closure still walks barrel
    // declarations, receiver hierarchies and return types independently.
    void candidates_for_slice(const Facts& facts,const Unit& unit,Spool& spool,
                              std::set<Id>& selected,Activity& stats) const {
        std::unordered_set<Text> active;
        if (sliced) {
            Reader input{facts.references};
            while (!input.empty()) {
                input.number();
                input.number();
                input.number();
                input.text();
                auto key=input.text();
                input.number();
                if (key.starts_with("es:export:")) key=key.substr(0,key.find('#'));
                if (!key.empty()) active.insert(key);
            }
        }
        for (const auto& key:unit.needs)
            if (!sliced || active.contains(key)) candidates(spool,key,selected,stats);
    }

    // Edge order is per caller. Interleaving between callers carries no
    // meaning, and the publisher emits every unresolved tail last.
    void restore(const Snapshot& graph,Id base,Graph& result) const {
        for (Id id=0;id<reuse.size();++id) {
            if (!reuse[id]) continue;
            auto n=graph.node(base+id);
            for (Id i=0;i<n.count;++i) {
                auto call=graph.call(n.first+i);
                Site site{call.line,call.column,std::string(graph.text(call.name)),std::string(graph.text(call.reason))};
                if (positions) shift.apply(site);
                if (call.target==unknown) result.nodes[id].unresolved.push_back(std::move(site));
                else result.edges.push_back({id,call.target,std::move(site)});
            }
        }
    }
};
}
