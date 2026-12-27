#include "profile_store.hpp"
#include "profile_scan.hpp"

namespace ct::profile {
namespace {
using storage::hash;
constexpr Text magic="CTPROF01";

// Keep the counters independent of the 32-bit declaration coordinates.
void put(Writer& w,uint64_t value) {
    w.number(Id(value));
    w.number(Id(value>>32));
}
uint64_t get(Reader& r) {
    uint64_t low=r.number();
    return low|(uint64_t(r.number())<<32);
}

// Bound a decoded row before invoking the shared independent-block decoder.
constexpr size_t rowLimit=32u<<20;
void check_frames(Text encoded) {
    Reader r{encoded};
    size_t remaining=rowLimit;
    while (!r.empty()) {
        auto lengths=r.number();
        size_t raw=lengths&65535;
        if (raw>remaining) throw std::length_error("oversized profile evidence");
        remaining-=raw;
        r.take(lengths>>16);
    }
}

// A row is self-contained so inserting an earlier file cannot renumber it.
std::string encode(const Evidence& data) {
    Writer w;
    w.number(Id(data.rules.size()));
    for (auto& r:data.rules) {
        w.text(r.kind); w.text(r.pattern);
        w.number(r.support); w.number(r.conflicts);
    }
    w.number(Id(data.declarations.size()));
    for (auto& d:data.declarations) {
        w.text(d.name); w.text(d.owner); w.text(d.rule);
        w.number(d.line); w.number(d.column); w.number(d.arity);
        w.number(d.weak); w.number(d.parentLine); w.number(d.parentColumn);
    }
    w.number(Id(data.calls.size()));
    for (auto& c:data.calls) {
        w.text(c.caller); w.text(c.name); w.text(c.receiver); w.text(c.type); w.text(c.style);
        w.number(c.line); w.number(c.column); w.number(c.arity);
        w.number(c.callerLine); w.number(c.callerColumn);
    }
    if (w.data.size()>rowLimit) throw std::length_error("oversized profile evidence");
    return codec::pack_record(w.data);
}

// Maintain sufficient statistics on PUT/DEL, including removal of obsolete
// patterns. Never decode unchanged rows in the update path.
void adjust(Spool& spool,Text path,const Evidence& data,bool add) {
    auto group=language(path);
    for (const auto& r:data.rules) {
        if (!r.support && !r.conflicts) continue;
        Spool::RuleKey key{group,r.kind,r.pattern};
        auto& [yes,no]=spool.ruleCounts[key];
        if (add) {
            yes+=r.support;
            no+=r.conflicts;
        } else {
            if (yes<r.support || no<r.conflicts) throw std::runtime_error("invalid profile counts");
            yes-=r.support;
            no-=r.conflicts;
            if (!yes && !no) spool.ruleCounts.erase(key);
        }
    }
}

// The aggregate follows the file rows so a new pattern does not shift them.
std::string totals(const Spool& spool) {
    Writer w;
    w.number(Id(spool.ruleCounts.size()));
    for (const auto& [key,count]:spool.ruleCounts) {
        const auto& [group,kind,pattern]=key;
        w.text(group); w.text(kind); w.text(pattern);
        put(w,count.first); put(w,count.second);
    }
    return std::move(w.data);
}
}

// Without a suffix, avoid sharing conventions with arbitrary other files.
std::string language(Text path) {
    auto dot=path.rfind('.');
    auto slash=path.rfind('/');
    if (dot==Text::npos || dot+1==path.size() || dot<=(slash==Text::npos?0:slash+1))
        return "/"+std::string(path);
    std::string suffix(path.substr(dot+1));
    for (auto& c:suffix) if (c>='A' && c<='Z') c+=32;
    return suffix;
}

// Decode only a requested or replaced row. Read fields in writer order.
Evidence decode(Text packed) {
    check_frames(packed);
    auto bytes=codec::unpack_record(packed);
    Reader r{bytes};
    Evidence data;
    for (Id n=r.number();n;--n) {
        Rule rule;
        rule.kind=r.text(); rule.pattern=r.text();
        rule.support=r.number(); rule.conflicts=r.number();
        data.rules.push_back(std::move(rule));
    }
    for (Id n=r.number();n;--n) {
        Declaration d;
        d.name=r.text(); d.owner=r.text(); d.rule=r.text();
        d.line=r.number(); d.column=r.number(); d.arity=r.number();
        d.weak=r.number()!=0; d.parentLine=r.number(); d.parentColumn=r.number();
        data.declarations.push_back(std::move(d));
    }
    for (Id n=r.number();n;--n) {
        Call c;
        c.caller=r.text(); c.name=r.text(); c.receiver=r.text(); c.type=r.text(); c.style=r.text();
        c.line=r.number(); c.column=r.number(); c.arity=r.number();
        c.callerLine=r.number(); c.callerColumn=r.number();
        data.calls.push_back(std::move(c));
    }
    r.end();
    return data;
}

// Validate the pinned sidecar before the first update frame. A graph from
// another revision cannot silently borrow these counts.
void load(const fs::path& folder,const Snapshot& graph,Spool& spool) {
    spool.profileMap=std::make_unique<Mapping>(folder/"profile.ctp");
    Reader r{spool.profileMap->view()};
    if (r.take(magic.size())!=magic || get(r)!=hash(graph.metadata()))
        throw std::runtime_error("profile and snapshot mismatch");
    auto rows=r.number();
    auto check=hash(spool.profileMap->view().substr(0,magic.size()+12));
    for (Id i=0;i<rows;++i) {
        auto path=r.text(),bytes=r.text();
        check=hash(bytes,hash(path,check));
        if (bytes.empty() || path.empty() || path.size()>4096 ||
            (!spool.profiles.empty() && spool.profiles.rbegin()->first>=path))
            throw std::runtime_error("invalid profile row");
        spool.profiles.emplace_hint(spool.profiles.end(),std::string(path),Spool::ProfileRow{bytes,{}});
    }
    auto summary=r.text();
    if (hash(summary,check)!=get(r)) throw std::runtime_error("profile checksum mismatch");
    r.end();
    Reader in{summary};
    for (Id n=in.number();n;--n) {
        Spool::RuleKey key{in.text(),in.text(),in.text()};
        auto support=get(in),conflicts=get(in);
        if (!spool.ruleCounts.emplace(key,std::pair{support,conflicts}).second)
            throw std::runtime_error("duplicate profile rule");
    }
    in.end();
}

// Each stream path occurs at most once, so removals always reference the base.
void remove(Spool& spool,const std::string& path) {
    auto it=spool.profiles.find(path);
    if (it==spool.profiles.end()) return;
    adjust(spool,path,decode(it->second.prior),false);
    spool.profiles.erase(it);
}

// Capture observations before the producer releases the current source.
void replace(Spool& spool,const File& file) {
    remove(spool,file.path);
    auto data=scan(file);
    adjust(spool,file.path,data,true);
    spool.profiles[file.path].fresh=spool.store(encode(data));
}

// Publish together with graph.ctg and facts.cti in the same private stage.
WriteStats save(const fs::path& folder,const fs::path& previous,Spool& spool) {
    BlockWriter output(folder/"profile.ctp",previous.empty()?previous:previous/"profile.ctp");
    Writer header;
    header.data=magic;
    put(header,hash(Snapshot(folder).metadata()));
    header.number(Id(spool.profiles.size()));
    auto check=hash(header.data);
    output.write(header.data.data(),header.data.size());
    for (const auto& [path,row]:spool.profiles) {
        std::string fresh;
        Text bytes=row.prior;
        if (bytes.empty()) {
            fresh=spool.load(row.fresh);
            bytes=fresh;
        }
        Writer prefix;
        prefix.text(path);
        prefix.number(Id(bytes.size()));
        output.write(prefix.data.data(),prefix.data.size());
        output.write(bytes.data(),bytes.size());
        check=hash(bytes,hash(path,check));
    }
    auto summary=totals(spool);
    Writer tail;
    tail.text(summary);
    put(tail,hash(summary,check));
    output.write(tail.data.data(),tail.data.size());
    return output.finish();
}

// Check the profile in folder against graph and recompute rule contributions.
// Return the pinned mapping on success and throw on inconsistent evidence.
std::unique_ptr<Mapping> verify(const fs::path& folder,const Snapshot& graph) {
    Spool stored,rebuilt;
    load(folder,graph,stored);
    for (const auto& [path,row]:stored.profiles)
        adjust(rebuilt,path,decode(row.prior),true);
    if (stored.ruleCounts!=rebuilt.ruleCounts) throw std::runtime_error("inconsistent profile totals");
    return std::move(stored.profileMap);
}
}
