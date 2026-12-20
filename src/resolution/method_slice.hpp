#pragma once
#include "dependencies.hpp"
#include "site_shift.hpp"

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
    static bool group(const Facts& facts,std::vector<Rows>& rows) {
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
            rows.at(access.caller).accesses.push_back(row.substr(0,row.size()-seq.data.size()));
            callers.push_back(access.caller);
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
