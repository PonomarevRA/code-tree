#pragma once
#include "query.hpp"
#include "fact_store.hpp"
#include <charconv>
#include <ostream>

namespace ct::pages {
// For search, offset is the next outgoing site within row. A path uses
// row zero and the next witness edge. unknown terminates either sequence.
struct Position {
    Id row=unknown,offset=0;
};

// Bind continuation to the graph header (including both checksums), request
// and position. This detects accidental mix-ups, not hostile modification.
class Cursor {
    uint64_t seed;

    // Consume exactly one unsigned decimal component and its separator.
    static Id number(Text& token) {
        Id value;
        auto end=token.data()+token.size();
        auto part=std::from_chars(token.data(),end,value);
        if (part.ec!=std::errc{} || part.ptr==end || *part.ptr!=':')
            throw std::invalid_argument("invalid query cursor");
        token.remove_prefix(part.ptr-token.data()+1);
        return value;
    }
public:
    Cursor(const Snapshot& graph,Text command,Text request) {
        seed=storage::hash(graph.encoded_header());
        seed=storage::hash(command,seed);
        seed=storage::hash(request,seed);
    }

    // Emit a canonical token so a malformed or stale cursor cannot skip a row.
    std::string encode(Position position) const {
        auto prefix=std::to_string(position.row)+":"+std::to_string(position.offset)+":";
        return prefix+std::to_string(storage::hash(prefix,seed));
    }

    // Reject changed endpoints, direction, search key and graph before use.
    Position decode(Text token) const {
        auto rest=token;
        Position result{number(rest),number(rest)};
        if (result.row==unknown || encode(result)!=token)
            throw std::invalid_argument("invalid or stale query cursor");
        return result;
    }
};

// Count actual reads. A site inspected but deferred by the byte cap will
// be read again on the next page and is explicitly reported as such.
struct Counts {
    size_t resolved=0,unresolved=0;
    size_t scanned() const { return resolved+unresolved; }
    void observe(Call call) {
        if (call.target==unknown) ++unresolved;
        else ++resolved;
    }
};

// Buffer only the current page. An atom is a node header with its first
// site, another unresolved site, or an entire edge. Never slice escaped JSON.
class Page {
    const Cursor& cursor;
    size_t maxBytes;
    std::string body;
    Position next;
    Text closing;
    bool publishable=false;
    bool roomForProbe=true;

    // Include every delimiter and the LF consumed by a line-based agent.
    std::string footer(Position position,Text reason,Counts counts,bool deferred) const {
        std::string out=R"(,"scanned":)"+std::to_string(counts.scanned());
        out+=R"(,"resolved":)"+std::to_string(counts.resolved);
        out+=R"(,"unresolved":)"+std::to_string(counts.unresolved);
        out+=deferred ? R"(,"deferred":1)" : R"(,"deferred":0)";
        if (reason.empty()) out+=R"(,"complete":true,"truncated":false,"stopReason":null)";
        else out+=R"(,"complete":false,"truncated":true,"stopReason":)"+quote(reason);
        out+=R"(,"nextCursor":)";
        out+=position.row==unknown ? "null" : quote(cursor.encode(position));
        return out+"}\n";
    }

    [[noreturn]] static void too_small() {
        throw std::invalid_argument("--max-bytes too small for a complete JSON item and continuation");
    }
public:
    Page(const Cursor& token,size_t bytes,std::string prefix,Text close="]")
        :cursor(token),maxBytes(bytes),body(std::move(prefix)),closing(close) {}

    // A search may discover one deferred site. Leave its counters room to
    // grow before reading it, without rejecting an exact-fit last item.
    bool can_probe() const { return roomForProbe; }

    // A single complete declaration may need less space than its first
    // fragment with a cursor if all remaining calls are resolved. Keep that
    // prefix provisionally and check the final envelope again at publication.
    bool append(Text atom,Text close,Position following,Counts counts,bool search=false) {
        size_t bytes=body.size()+atom.size()+close.size();
        if (bytes>maxBytes) return false;
        bool fits=true;
        // Most of a page needs no per-site formatting of the envelope.
        // Near the cap measure the actual cursor and counter widths.
        if (maxBytes-bytes<512) {
            bool more=following.row!=unknown;
            auto tail=footer(following,more ? "bytes" : "",counts,false);
            fits=bytes+tail.size()<=maxBytes;
            if (!fits && (publishable || !search || !more || bytes+footer({},"",counts,false).size()>maxBytes))
                return false;
            // At most two counters can gain a digit on one extra read.
            roomForProbe=!fits || bytes+tail.size()+2<=maxBytes;
        }
        body+=atom;
        closing=close;
        next=following;
        publishable=fits;
        return true;
    }

    // Never publish an empty page with a cursor that cannot advance.
    void emit(std::ostream& out,Counts counts,Text reason={},bool deferred=false) const {
        if (!publishable && reason=="bytes") too_small();
        auto tail=footer(next,reason,counts,deferred);
        if (body.size()+closing.size()+tail.size()>maxBytes) too_small();
        out<<body<<closing<<tail;
    }
};
}
