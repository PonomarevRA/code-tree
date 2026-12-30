#include "stream.hpp"
#include "archive_session.hpp"
#include "graph/reverse_segments.hpp"
#include "graph/format.hpp"
#include "graph/insertion.hpp"
#include "graph/edge_blocks.hpp"
#include <algorithm>
#include <bit>
#include <numeric>
#include <functional>
#include <tuple>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace ct {
static_assert(sizeof(size_t)>=8 && std::endian::native==std::endian::little);
static_assert(sizeof(Header)==36 && sizeof(Vertex)==44 && sizeof(Call)==24);

namespace {
constexpr size_t boundary=graph_format::alignment;
constexpr Id basis = 2166136261u;

// FNV-1a detects accidental changes. It does not authenticate a snapshot.
Id checksum(Text bytes, Id seed=basis) {
    for (unsigned char c:bytes) seed=(seed^c)*16777619u;
    return seed;
}

// Use the exact on-disk byte representation of trivially copyable records.
template<class T> Text bytes(const std::vector<T>& rows) {
    if (rows.empty()) return {};
    return {reinterpret_cast<const char*>(rows.data()),rows.size()*sizeof(T)};
}

// Reserve the all-ones target for unresolved calls.
Id checked(size_t value) {
    if (value >= unknown) throw std::length_error("snapshot exceeds 32-bit limit");
    return static_cast<Id>(value);
}

// Store only pool offsets in the transient hash table. A million distinct
// signatures otherwise require a million heap nodes with borrowed string views.
class Strings {
    std::vector<Id> offsets;
    size_t used=0;

public:
    // Views into the pool expire on the next insertion. Only offsets survive growth.
    Text value(Id offset) const {
        Id length;
        std::memcpy(&length,pool.data()+offset,sizeof(length));
        return Text(pool).substr(size_t(offset)+sizeof(Id),length);
    }

private:
    // Linear probing stops at the first empty slot. Grow below 75% occupancy.
    size_t slot(Text key) const {
        size_t mask=offsets.size()-1;
        size_t i=std::hash<Text>{}(key)&mask;
        while (offsets[i]!=unknown && value(offsets[i])!=key) i=(i+1)&mask;
        return i;
    }

    // Power-of-two capacity lets the probe wrap without division.
    void grow() {
        std::vector<Id> larger(offsets.empty() ? 256 : offsets.size()*2,unknown);
        offsets.swap(larger);
        for (Id offset:larger)
            if (offset!=unknown) offsets[slot(value(offset))]=offset;
    }
public:
    std::string pool;

    // Reuse equal fields, preserving embedded NUL and exact UTF-8 bytes.
    Id add(Text text) {
        if (used*4>=offsets.size()*3) grow();
        size_t index=slot(text);
        if (offsets[index]!=unknown) return offsets[index];
        Id offset=checked(pool.size()), length=checked(text.size());
        checked(pool.size()+sizeof(Id)+length);
        pool.append(reinterpret_cast<const char*>(&length),sizeof(length));
        pool.append(text);
        offsets[index]=offset;
        ++used;
        return offset;
    }
};

// Bucket sites by caller and index only resolved sites by target.
// Both directions preserve repeated calls in their original per-caller order.
struct Layout {
    Strings strings;
    std::vector<Vertex> nodes;
    std::vector<Call> calls;
    std::vector<Id> reverse, locations;

    // Calculate non-overlapping ranges before scattering any edge.
    void ranges(const Graph& graph) {
        nodes.reserve(checked(graph.nodes.size()));
        checked(graph.edges.size());
        size_t total = graph.edges.size();
        for (const Node& n: graph.nodes) {
            total += n.unresolved.size();
            checked(total);
            nodes.push_back({strings.add(n.file),n.line,n.column,strings.add(n.name),
                strings.add(n.kind),strings.add(n.signature),strings.add(n.provider),
                0,checked(n.unresolved.size()),0,0});
        }
        for (const Edge& e: graph.edges) {
            ++nodes.at(e.source).count;
            ++nodes.at(e.target).incoming;
        }
        Id out=0, in=0;
        for (auto& n: nodes) {
            n.first=out;
            n.reverse=in;
            out+=n.count;
            in+=n.incoming;
        }
        calls.resize(total);
        reverse.resize(graph.edges.size());
    }

    // Sort by physical source position for lookup without an on-disk string ID per node.
    void index(const Graph& graph) {
        locations.resize(nodes.size());
        std::iota(locations.begin(),locations.end(),0u);
        auto key = [&](Id id) {
            const auto& n=graph.nodes[id];
            return std::tie(n.file,n.line,n.column);
        };
        std::sort(locations.begin(),locations.end(),[&](Id a, Id b){ return key(a)<key(b); });
        for (size_t i=1;i<locations.size();++i)
            if (key(locations[i-1])==key(locations[i])) throw std::runtime_error("duplicate declaration");
    }

    // Keep unknown calls on the caller so absence of an edge is auditable.
    void populate(const Graph& graph) {
        std::vector<Id> out(nodes.size()), in(nodes.size());
        auto place = [&](Id source, Id target, const Site& s) {
            Id slot=nodes[source].first+out[source]++;
            calls[slot]={source,target,s.line,s.column,strings.add(s.name),strings.add(s.reason)};
            if (target!=unknown) reverse[nodes[target].reverse+in[target]++]=slot;
        };
        for (const Edge& e: graph.edges) place(e.source,e.target,e.site);
        for (Id i=0;i<nodes.size();++i)
            for (const auto& s: graph.nodes[i].unresolved) place(i,unknown,s);
    }
};

}

namespace {
// Both the analyzer and the offline converter provide the same five logical sections.
using Sections=std::array<Text,5>;
constexpr size_t widths[]={sizeof(Vertex),sizeof(Call),sizeof(Id),sizeof(Id)};

// Write one section at a time so encoding need not duplicate the entire graph.
// The body checksum covers directories and encoded bytes, including codec tags.
WriteStats write_snapshot(BlockWriter& stream,Header header,const Sections& sections,
                          const EdgeBlocks* calls,const EdgeBlocks* reverse) {
    size_t position=sizeof(header);
    header.body_check=basis;
    stream.write(reinterpret_cast<const char*>(&header),sizeof(header));
    auto emit=[&](Text bytes) {
        position+=bytes.size();
        header.body_check=checksum(bytes,header.body_check);
        if (!bytes.empty()) stream.write(bytes.data(),bytes.size());
    };
    for (size_t i=0;i<sections.size();++i) {
        // The segmented layout keeps the logical edge count in the header. The extra word
        // prefixes the reverse section only, including for an empty graph.
        if (i==2 && graph_format::layout(header.version)==graph_format::segmented) {
            Id slots=checked(sections[i].size()/sizeof(Id));
            emit(Text(reinterpret_cast<const char*>(&slots),sizeof(slots)));
        }
        if (calls && i==1) calls->replay(emit);
        else if (reverse && i==2) reverse->replay(emit);
        else if (i<4) emit(codec::numbers(sections[i],widths[i],graph_format::uses_padding(header.version) && i<3));
        else emit(codec::strings(sections[i]));
        // A few bytes of compression drift in calls must not move the entire
        // reverse table, location index and string pool on every update.
        if (graph_format::uses_padding(header.version) && i<4 && position%boundary) {
            static constexpr char zeros[boundary]={};
            emit(Text(zeros,boundary-position%boundary));
        }
    }
    return stream.finish({reinterpret_cast<const char*>(&header),sizeof(header)});
}

// Reserve the output directory exclusively. A reader sees graph.ctg only after close.
WriteStats save(const fs::path& folder, Header header, const Sections& sections,const EdgeBlocks* calls=nullptr,
                const EdgeBlocks* reverse=nullptr,const fs::path& previous={}) {
    if (ArchiveSession::writing(folder)) {
        BlockWriter stream(folder/"graph.ctg",{});
        return write_snapshot(stream,header,sections,calls,reverse);
    }
    if (!fs::create_directories(folder)) throw std::runtime_error("output exists");
    const auto temp=folder/"graph.partial";
    try {
        BlockWriter stream(temp,previous.empty()?previous:previous/"graph.ctg");
        auto stats=write_snapshot(stream,header,sections,calls,reverse);
        fs::rename(temp,folder/"graph.ctg");
        return stats;
    } catch (...) {
        std::error_code ignored;
        fs::remove(temp,ignored);
        fs::remove(folder,ignored);
        throw;
    }
}
}

void publish(const fs::path& folder, const Graph& graph, Text metadata) {
    Layout data;
    data.ranges(graph);
    data.index(graph);
    data.populate(graph);
    Header header{graph_format::magic,graph_format::compact,data.strings.add(metadata),checked(data.nodes.size()),
        checked(data.reverse.size()),checked(data.calls.size()),checked(data.strings.pool.size()),
        checksum(metadata),basis};
    save(folder,header,{bytes(data.nodes),bytes(data.calls),bytes(data.reverse),
                        bytes(data.locations),data.strings.pool});
}

namespace {
// Keep fixed-width declaration rows, one destination word per call and the
// encoded calls. No project-wide Node, Edge or source arrays are required.
struct Appender {
    Strings strings;
    storage::Scratch spool;
    EdgeBlocks calls;
    const Table<Call>* priorCalls;
    std::vector<Call> buffer;
    std::vector<Vertex> nodes;
    std::vector<Id> targets, reverse, locations;
    std::vector<Id> degrees;
    Id edges=0, consumed=0;

    Appender(Id total,bool padded,const Snapshot* base):
        calls(padded,&spool),priorCalls(base?&base->call_pages():nullptr),degrees(total) {
        nodes.reserve(total);
        buffer.reserve(codec::rows);
    }

    // Forward sites arrive in final order. Hold only the current uncompressed page.
    void flush() {
        if (buffer.empty()) return;
        calls.append<Call>(buffer,priorCalls);
        buffer.clear();
    }

    // Freeze each declaration as a compact vertex before any edge strings enter the pool.
    void declare(const Node& n) {
        if (nodes.size()==degrees.size()) throw std::runtime_error("extra declaration");
        nodes.push_back({strings.add(n.file),n.line,n.column,strings.add(n.name),strings.add(n.kind),
                         strings.add(n.signature),strings.add(n.provider),0,0,0,0});
    }

    // A missing target has no incoming slot. Keep it in the caller's own range.
    void site(Id caller,Id target,const Site& s) {
        checked(targets.size()+1);
        if (target!=unknown) {
            ++degrees.at(target);
            ++edges;
        }
        targets.push_back(target);
        buffer.push_back({caller,target,s.line,s.column,strings.add(s.name),strings.add(s.reason)});
        if (buffer.size()==codec::rows) flush();
    }

    // Stable scatter retains parallel sites and avoids a graph-wide edge sort.
    void append(const Graph& group) {
        if (consumed+group.nodes.size()>nodes.size()) throw std::runtime_error("extra declarations");
        std::vector<Id> start(group.nodes.size()+1);
        checked(group.edges.size());
        for (auto& e:group.edges) {
            if (e.target==unknown || e.source>=group.nodes.size()) throw std::runtime_error("invalid call");
            ++start[e.source+1];
        }
        std::partial_sum(start.begin(),start.end(),start.begin());
        auto cursor=start;
        std::vector<Id> order(group.edges.size());
        for (Id i=0;i<group.edges.size();++i) order[cursor[group.edges[i].source]++]=i;
        for (Id i=0;i<group.nodes.size();++i) {
            auto& n=group.nodes[i];
            Id caller=consumed++,first=checked(targets.size());
            nodes[caller].first=first;
            for (Id j=start[i];j<start[i+1];++j) {
                auto& edge=group.edges[order[j]];
                site(caller,edge.target,edge.site);
            }
            for (auto& s:n.unresolved) site(caller,unknown,s);
            nodes[caller].count=checked(targets.size())-first;
        }
    }

    // Reuse degree counters as cursors once all forward destinations are known.
    void finish(bool segmented) {
        if (nodes.size()!=degrees.size() || consumed!=nodes.size()) throw std::runtime_error("missing declarations");
        flush();
        size_t offset=0,start=0;
        for (Id i=0;i<nodes.size();++i) {
            auto& n=nodes[i];
            n.incoming=degrees[i];
            degrees[i]=n.reverse=checked(offset);
            offset+=n.incoming;
            if (segmented && reverse_segments::ends_after(i,nodes.size())) {
                offset=start+reverse_segments::capacity(offset-start);
                start=offset;
            }
        }
        // Value initialization makes unused slots canonical zero words.
        reverse.resize(checked(offset));
        for (Id j=0;j<targets.size();++j) {
            Id target=targets[j];
            if (target!=unknown) reverse[degrees[target]++]=j;
        }
        std::vector<Id>().swap(degrees);
        std::vector<Id>().swap(targets);
        locations.resize(nodes.size());
        std::iota(locations.begin(),locations.end(),0u);
        auto key=[&](Id i) {
            auto& n=nodes[i];
            return std::tuple(strings.value(n.file),n.line,n.column);
        };
        std::sort(locations.begin(),locations.end(),[&](Id a,Id b){return key(a)<key(b);});
        for (size_t i=1;i<locations.size();++i)
            if (key(locations[i-1])==key(locations[i])) throw std::runtime_error("duplicate declaration");
    }
};
}

// Publish the stable forward scatter and reverse slot order. Reuse checks
// run on the final numeric rows, after any declaration or string remapping.
WriteStats publish_stream(const fs::path& folder,Id total,Declarations declare,NextGroup next,Metadata meta,
                          const fs::path& previous,bool indexed,bool segmented,
                          const Snapshot* base,Activity* activity) {
    Id version=indexed && total>=4096 ? graph_format::padded : graph_format::compact;
    if (segmented) version=graph_format::segmented;
    bool padded=graph_format::uses_padding(version);
    Appender writer(total,padded,base);
    declare([&](const Node& n){ writer.declare(n); });
    for (;;) {
        Graph group;
        if (!next(group)) break;
        writer.append(group);
    }
    Id sites=checked(writer.targets.size());
    writer.finish(segmented);
    auto callBlocks=writer.calls.finish();
    EdgeBlocks reverse(padded);
    if (base || padded) {
        // Use final slot indices, including segment slack. A new declaration
        // can shift caller IDs without changing the incoming site sequence.
        std::span<const Id> slots=writer.reverse;
        while (!slots.empty()) {
            auto count=std::min(codec::rows,slots.size());
            reverse.append(slots.first(count),base?&base->reverse_pages():nullptr);
            slots=slots.subspan(count);
        }
        auto reverseBlocks=reverse.finish();
        if (activity && base) {
            activity->callBlocks=callBlocks;
            activity->reverseBlocks=reverseBlocks;
        }
    }
    auto json=meta({total,writer.edges,sites-writer.edges});
    Header header{graph_format::magic,version,writer.strings.add(json),total,writer.edges,sites,
                  checked(writer.strings.pool.size()),checksum(json),basis};
    return save(folder,header,{bytes(writer.nodes),{},bytes(writer.reverse),bytes(writer.locations),
                        writer.strings.pool},&writer.calls,(base || padded)?&reverse:nullptr,previous);
}

// Inspect the opened descriptor itself. A replaced pathname cannot change its length.
Mapping::Mapping(const fs::path& path,bool allowEmpty) {
    owner=ArchiveSession::open(path);
    if (owner) {
        data_=owner->data();
        size_=owner->size();
        if (!allowEmpty && !size_) throw std::runtime_error("empty archive artifact");
        return;
    }
    int fd=::open(path.c_str(),O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
    if (fd<0) throw std::runtime_error("cannot open snapshot");
    struct stat st{};
    if (::fstat(fd,&st) || !S_ISREG(st.st_mode) || st.st_size<0 || (!allowEmpty && !st.st_size)) {
        ::close(fd);
        throw std::runtime_error("invalid snapshot file");
    }
    size_=st.st_size;
    if (!size_) { ::close(fd); return; }
    auto bytes=::mmap(nullptr,size_,PROT_READ,MAP_PRIVATE,fd,0);
    ::close(fd);
    if (bytes==MAP_FAILED) throw std::runtime_error("cannot map snapshot");
    data_=static_cast<const char*>(bytes);
}
Mapping::~Mapping() { if (!owner && size_) ::munmap(const_cast<char*>(data_),size_); }

GraphFile::GraphFile(const fs::path& path) {
    auto source=ArchiveSession::ranges(path);
    if (!source.read) mapping=std::make_unique<Mapping>(path);
    else {
        reader=std::move(source.read);
        length=source.size;
    }
}

// Validate regular section bounds and any redirect directory before exposing
// page lookups. Payload validation is still lazy until an explicit verify.
Snapshot::Snapshot(const fs::path& folder):mapping_(folder/"graph.ctg") {
    auto bytes=range();
    header_=bytes.take(sizeof(Header)).field<Header>();
    graph_format::validate(header_);
    if (header_.version==graph_format::inserted) {
        auto delta=std::make_shared<Insertion>();
        delta->open(bytes,header_);
        insertion=std::move(delta);
    }
    const auto& physical=insertion?insertion->info.base:header_;
    auto bodySize=bytes.size()+sizeof(Header);
    bool padded=graph_format::uses_padding(physical.version);
    auto align_section=[&] {
        if (!padded) return;
        size_t offset=bodySize-bytes.size();
        size_t n=(boundary-offset%boundary)%boundary;
        bytes.take(n).visit([](Text padding) {
            if (padding.find_first_not_of(char(0))!=Text::npos)
                throw std::runtime_error("invalid section padding");
        });
    };
    nodes_.take(bytes,physical.nodes,padded);
    align_section();
    calls_.take(bytes,physical.sites,padded);
    align_section();
    reverseSlots_=physical.edges;
    if (segmented()) {
        reverseSlots_=bytes.take(sizeof(Id)).field<Id>();
        if (!reverse_segments::valid_size(physical.nodes,physical.edges,reverseSlots_))
            throw std::runtime_error("invalid reverse slot count");
    }
    if (insertion) insertion->validate_slots(reverseSlots_);
    reverse_.take(bytes,reverseSlots_,padded);
    align_section();
    locations_.take(bytes,physical.nodes);
    align_section();
    encodedPool_=bytes;
    pages_.take(bytes,physical.bytes);
    if (header_.version & graph_format::redirected) {
        encodedPool_=encodedPool_.slice(0,encodedPool_.size()-bytes.size());
        calls_.take_overflow(bytes);
        reverse_.take_overflow(bytes);
        if (!calls_.directory().overflow().size() && !reverse_.directory().overflow().size())
            throw std::runtime_error("empty edge redirects");
    }
    if (!bytes.empty()) throw std::runtime_error("trailing snapshot bytes");
    if (checksum(metadata())!=header_.meta_check) throw std::runtime_error("damaged metadata");
}

bool Snapshot::segmented() const { return graph_format::layout(header_.version)==graph_format::segmented; }

// Keep physical lookups in the hot inline path for regular snapshots.
Vertex Snapshot::inserted_node(Id id) const { return insertion->node(nodes_,id); }
Call Snapshot::inserted_call(Id id) const { return insertion->call(calls_,id); }
Id Snapshot::inserted_rank(Id rank) const { return insertion->location(locations_,rank); }
Id Snapshot::inserted_site(Id slot) const { return insertion->reverse(reverse_,reverseSlots_,slot); }
Id Snapshot::reverse_slots() const {
    return reverseSlots_+(insertion?insertion->info.incomingCount:0);
}

// An interned duplicate metadata value may refer to an earlier string.
bool Snapshot::can_replace_metadata() const {
    return !insertion && size_t(header_.metadata)+4+metadata().size()==header_.bytes;
}

// Keep the numeric rows and unchanged string pages. Older physical edge
// groups acquire the same reserve as a fresh build during the rewrite.
PatchStats Snapshot::replace_metadata(const fs::path& folder,const fs::path& previous,Text json) const {
    std::array<codec::Replacements,4> changes;
    return rewrite(folder,previous,json,changes);
}

// Reuse unaffected location and string pages when edited numeric sections
// change length. A sparse overflow keeps the old slots and moves only the
// oversized payloads after the pool, under the same body checksum.
PatchStats Snapshot::rewrite(const fs::path& folder,const fs::path& previous,Text json,
                             std::array<codec::Replacements,4>& changes) const {
    // Plan the two directions independently before splicing the physical slots.
    auto outgoing=align_edge_edits(calls_,sites(),changes[1]);
    auto incoming=align_edge_edits(reverse_,reverse_slots(),changes[2]);
    auto tail=pages_.changed_tail(header_.metadata,json);
    size_t page=header_.metadata/codec::page;
    size_t count=(size_t(header_.bytes)+codec::page-1)/codec::page;
    auto start=encodedPool_.field<uint64_t>(page*8);
    if (start<(count+1)*8 || start>encodedPool_.size()) throw std::runtime_error("invalid tail offset");
    uint64_t end=start+tail.size();
    if (!ArchiveSession::writing(folder) && !fs::create_directory(folder)) throw std::runtime_error("output exists");
    BlockWriter output(folder/"graph.ctg",previous/"graph.ctg");
    auto h=header_;
    h.version=graph_format::layout(h.version);
    if (!outgoing.empty() || !incoming.empty()) h.version|=graph_format::redirected;
    h.meta_check=checksum(json);
    h.body_check=basis;
    output.write(reinterpret_cast<const char*>(&h),sizeof(h));
    size_t position=sizeof(h);
    auto emit=[&](Text bytes) {
        output.write(bytes.data(),bytes.size());
        h.body_check=checksum(bytes,h.body_check);
        position+=bytes.size();
    };
    auto section=[&](const auto& table,const codec::Replacements& edits) {
        table.directory().splice(edits,emit);
        if (graph_format::uses_padding(h.version) && position%boundary) {
            static constexpr char zeros[boundary]={};
            emit(Text(zeros,boundary-position%boundary));
        }
    };
    section(nodes_,changes[0]);
    section(calls_,changes[1]);
    if (segmented()) emit(Text(reinterpret_cast<const char*>(&reverseSlots_),sizeof(reverseSlots_)));
    section(reverse_,changes[2]);
    section(locations_,changes[3]);
    encodedPool_.slice(0,(page+1)*8).visit(emit);
    for (size_t i=page;i<count;++i) emit({reinterpret_cast<const char*>(&end),8});
    encodedPool_.slice((count+1)*8,start-(count+1)*8).visit(emit);
    emit(tail);
    if (h.version & graph_format::redirected) {
        outgoing.write(emit);
        incoming.write(emit);
    }
    auto graph=output.finish({reinterpret_cast<const char*>(&h),sizeof(h)});
    return {graph,outgoing.changed(changes[1]),changes[0].size(),incoming.changed(changes[2]),changes[3].size()};
}

// Validate both length prefix and payload, even for a malformed snapshot.
Text Snapshot::text(Id offset) const {
    if (insertion && offset>=insertion->info.base.bytes) return insertion->text(offset);
    return pages_.text(offset);
}

std::string Snapshot::key(Id index) const {
    auto n=node(index);
    return std::string(text(n.file))+":"+std::to_string(n.line)+":"+std::to_string(n.column);
}

// Split from the right so that a colon in a source path is unambiguous.
Id Snapshot::find(Text key) const {
    auto part=[&]() {
        size_t pos=key.rfind(':');
        if (pos==Text::npos || pos+1==key.size()) throw std::invalid_argument("expected file:line:column");
        uint64_t value=0;
        for (char c:key.substr(pos+1)) {
            if (c<'0' || c>'9') throw std::invalid_argument("bad coordinate");
            value=value*10+c-'0';
            if (value>=unknown) throw std::invalid_argument("coordinate overflow");
        }
        key=key.substr(0,pos);
        return Id(value);
    };
    Id col=part(),line=part();
    auto needle=std::tuple(key,line,col);
    Id first=0,last=size();
    while (first<last) {
        Id mid=first+(last-first)/2;
        Id id=location(mid);
        auto n=node(id);
        auto here=std::tuple(text(n.file),n.line,n.column);
        if (here==needle) return id;
        if (here<needle) first=mid+1;
        else last=mid;
    }
    throw std::invalid_argument("unknown node");
}

// The forward scan writes each site in order. Provision one 16 KiB page at
// a time, so an invalid degree cannot force an eager graph-sized allocation.
class VerifiedTargets {
    static constexpr size_t count=4096;
    std::vector<std::unique_ptr<Id[]>> pages;
public:
    void append(size_t site,Id target) {
        if (site%count==0) pages.emplace_back(std::make_unique_for_overwrite<Id[]>(count));
        pages.back()[site%count]=target;
    }
    // Only successfully scanned sites may be consumed. Reject duplicates.
    bool consume(size_t site,Id target) {
        auto& value=pages[site/count][site%count];
        if (value!=target) return false;
        value=unknown;
        return true;
    }
};

// Check partitioning and referential integrity in both directions. A duplicate
// incoming entry would otherwise be indistinguishable from a parallel call.
void Snapshot::verify() const {
    Id body=basis;
    range().drop(sizeof(Header)).visit([&](Text bytes){ body=checksum(bytes,body); });
    if (body!=header_.body_check)
        throw std::runtime_error("damaged snapshot body");
    check_utf8(metadata());
    // Check that locations form a strictly ordered permutation. This replaces
    // one binary search per vertex and avoids re-decoding distant blocks.
    std::tuple<Text,Id,Id> previous;
    for (Id i=0;i<size();++i) {
        auto n=node(location(i));
        auto key=std::tuple(text(n.file),n.line,n.column);
        if (i && key<=previous) throw std::runtime_error("invalid location order");
        previous=key;
    }
    // Live edges contribute to totals. Only physical offsets skip reserved slots.
    size_t out=0,in=0,bound=0,slot=0,start=0;
    VerifiedTargets targets;
    for (Id i=0;i<size();++i) {
        auto n=node(i);
        if (!n.line || !n.column || n.first!=out || (!insertion && n.reverse!=slot))
            throw std::runtime_error("invalid declaration index");
        for (Id field:{n.file,n.name,n.kind,n.signature,n.provider}) check_utf8(text(field));
        out+=n.count;
        in+=n.incoming;
        slot+=n.incoming;
        if (out>sites() || in>header_.edges || size_t(n.reverse)+n.incoming>reverse_slots())
            throw std::runtime_error("invalid degree");
        if (!insertion && segmented() && reverse_segments::ends_after(i,size())) {
            start+=reverse_segments::capacity(slot-start);
            if (start>reverseSlots_) throw std::runtime_error("invalid reverse segment");
            for (;slot<start;++slot)
                if (incoming(Id(slot))) throw std::runtime_error("nonzero reverse reserve");
        }
        for (size_t j=n.first;j<out;++j) {
            auto c=call(j);
            if (c.source!=i || (c.target!=unknown && c.target>=size()) || !c.line || !c.column)
                throw std::runtime_error("invalid site");
            check_utf8(text(c.name));
            check_utf8(text(c.reason));
            targets.append(j,c.target);
            bound+=c.target!=unknown;
        }
    }
    // Consume each target once. The extra four bytes per site during a full
    // check avoid random decompression for every reverse edge.
    for (Id i=0;i<size();++i) {
        auto n=node(i);
        Id prior=0;
        for (size_t j=0;j<n.incoming;++j) {
            Id site=incoming(n.reverse+j);
            if (site>=out || !targets.consume(site,i) || (segmented() && j && site<=prior))
                throw std::runtime_error("invalid incoming edge");
            prior=site;
        }
    }
    if (out!=sites() || in!=header_.edges || in!=bound || (!insertion && slot!=reverseSlots_)) throw std::runtime_error("invalid totals");
}
}
