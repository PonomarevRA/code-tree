#pragma once
#include "business_tokens.hpp"

namespace ct::business {
// A dotted SQL name always keeps its schema. Quoted and dynamically computed
// names are deliberately unsupported, so a fragment cannot bind by suffix.
struct SqlName {
    String label,key;
    size_t end;
};

inline SqlName sql_name(const Tokens& ts,size_t i) {
    SqlName name{{},{},i};
    if (!ts.word(i)) return name;
    name.label=ts[i].raw;
    name.key=ts[i].key;
    while (ts.at(i+1)=="." && ts.word(i+2)) {
        i+=2;
        name.label+="."+String(ts[i].raw);
        name.key+="."+ts[i].key;
        if (name.key.size()>4096) throw Invalid{};
    }
    name.end=i+1;
    return name;
}

// SQL statement order is evidence local to this script, never a database catalog.
// Keep negative evidence separate from local candidates so a global lookup cannot
// revive a unique declaration that has gone out of scope.
class SqlTables {
    struct Declaration { size_t position; bool temporary; };
    struct Changes { Names created,dropped; };
    const Tokens& ts;
    std::unordered_map<String,Declaration> declarations;
    std::unordered_map<View,Changes> prepared;
    Names unavailable,on_commit_drop;
    Changes pending;
    bool transaction=false,opaque_call=false,session_read_only=false,read_only=false;

    // Record explicit names only. An earlier function in the transaction can
    // hold a cursor or abort the transaction. Do not infer a successful DROP.
    void drop(size_t i) {
        if (ts.at(i)=="if" && ts.at(i+1)=="exists") i+=2;
        while (ts.word(i)) {
            auto name=sql_name(ts,i);
            auto found=declarations.find(name.key);
            if (found!=declarations.end() && (!read_only || found->second.temporary) &&
                !(transaction && opaque_call) && unavailable.insert(name.key).second) {
                if (transaction) pending.dropped.insert(name.key);
                on_commit_drop.erase(name.key);
            }
            if (ts.at(name.end)!=",") break;
            i=name.end+1;
        }
    }

    // A savepoint rollback cannot prove that any particular DROP survived.
    void restore_drops() {
        for (const auto& key:pending.dropped) unavailable.erase(key);
        pending.dropped.clear();
    }

    // End a simple transaction. PREPARE suspends its changes under an opaque,
    // file-local literal. Only a matching COMMIT PREPARED can reapply them.
    void finish(bool commit,View label={}) {
        if (!commit) {
            for (const auto& key:pending.dropped) unavailable.erase(key);
        }
        for (const auto& key:commit ? on_commit_drop : pending.created) {
            unavailable.insert(key);
            local.erase(key);
        }
        if (!label.empty()) prepared[label]=std::move(pending);
        pending={};
        on_commit_drop.clear();
        transaction=opaque_call=false;
        read_only=session_read_only;
    }

    // Use a two-phase transaction name only within the current input buffer.
    void resolve_prepared(size_t i,bool commit) {
        if (!ts.literal(i)) return;
        auto found=prepared.find(ts[i].raw);
        if (found==prepared.end()) return;
        if (commit) {
            for (const auto& key:found->second.created) unavailable.erase(key);
            for (const auto& key:found->second.dropped) unavailable.insert(key);
        }
        prepared.erase(found);
    }

    // Recognize literal READ ONLY / READ WRITE options without evaluating settings.
    bool access_mode(size_t i,bool fallback) const {
        for (;i<ts.size() && ts.at(i)!=";";i=ts.next(i)) {
            if (ts.at(i)!="read") continue;
            if (ts.at(i+1)=="only") return true;
            if (ts.at(i+1)=="write") return false;
        }
        return fallback;
    }
public:
    struct Table { Id id; size_t position; };
    std::unordered_map<String,Table> local;
    explicit SqlTables(const Tokens& input):ts(input) {}

    // Only suppress edges to this file's own known table, never unknown catalog names.
    bool expired(const String& key,size_t position) const {
        auto entry=declarations.find(key);
        if (entry==declarations.end()) return false;
        auto [start,temporary]=entry->second;
        return unavailable.contains(key) || !ts.same_database(start,position) ||
               (temporary && !ts.same_session(start,position));
    }

    // A fresh unconditional CREATE supplies a local candidate. Duplicate live
    // definitions stay ambiguous until the next scope boundary.
    void define(const SqlName& name,size_t i,Id id,size_t end,bool temporary,bool conditional) {
        declarations[name.key]={i,temporary};
        unavailable.erase(name.key);
        if (conditional) return;
        if (transaction) pending.created.insert(name.key);
        auto [it,unique]=local.emplace(name.key,Table{id,i});
        if (!unique) it->second={UINT32_MAX,i};
        for (size_t p=name.end;p+2<end;p=ts.next(p)) {
            if (ts.at(p)=="on" && ts.at(p+1)=="commit" && ts.at(p+2)=="drop")
                on_commit_drop.insert(name.key);
        }
    }

    // Update the scope once per top-level statement, never within a routine or view.
    void advance(size_t i) {
        auto first=ts.at(i),second=ts.at(i+1);
        if (i && !ts.same_session(i-1,i)) {
            local.clear();
            session_read_only=false;
            finish(false);
            if (!ts.same_database(i-1,i)) prepared.clear();
        }
        if (first=="begin" || (first=="start" && second=="transaction")) {
            transaction=true;
            read_only=access_mode(i+1,session_read_only);
        } else if ((first=="commit" || first=="rollback") && second=="prepared") {
            resolve_prepared(i+2,first=="commit");
        } else if (first=="rollback" && (second=="to" ||
                   ((second=="work" || second=="transaction") && ts.at(i+2)=="to"))) {
            restore_drops();
            local.clear();
        } else if (first=="abort" || first=="rollback" || (first=="prepare" && second=="transaction")) {
            if (first!="prepare" || !transaction) local.clear();
            finish(false,first=="prepare" && ts.literal(i+2) ? ts[i+2].raw : View{});
        } else if (first=="commit" || first=="end") {
            finish(true);
        } else if (first=="drop" || first=="alter" || first=="set" || first=="reset" ||
                   first=="use" || first=="discard") {
            if (first=="drop" && second=="table") drop(i+2);
            if (first=="set" && second=="session" && ts.at(i+2)=="characteristics")
                read_only=session_read_only=access_mode(i+3,session_read_only);
            if (first=="set" && second=="transaction") read_only=access_mode(i+2,read_only);
            local.clear();
        } else if (transaction && (first=="call" ||
                   (first=="select" && ts.word(i+1) && ts.at(i+2)=="("))) {
            opaque_call=true;
        }
    }
};
} // namespace ct::business
