#include "report.hpp"
#include <charconv>
#include <ostream>
#include <set>

namespace ct::trace {
namespace {
enum Evidence : unsigned { guarded=1,constant=2,nullPath=4,open=8,opaque=16 };

// Distinguish a positive test from a known non-null constructor or literal.
// An unguarded external input does not establish that null actually occurred.
Text coverage(unsigned bits) {
    if (!bits || (bits&opaque)) return "unknown";
    if (bits==guarded) return "guarded";
    if (!(bits&(open|nullPath))) return "non-null";
    if (bits&(guarded|constant)) return "mixed";
    return bits&nullPath?"null-path":"unproven";
}

// Stop the proof at the nearest applicable check, but keep earlier origins
// visible in the graph. Forward-only discoveries cannot strengthen a proof.
unsigned evidence(const Row& row) {
    if (row.uncertain || row.value->castProjection) return opaque;
    // A non-null receiver does not establish anything about its members.
    if (!row.key.path.empty()) return 0;
    if (row.guardTarget!=none) return guarded;
    switch (row.value->state) {
        case State::guarded: return guarded;
        case State::nonnull: return constant;
        case State::null_value: return nullPath;
        case State::unknown: return opaque;
        default: return 0;
    }
}

// Union the evidence from all predecessors once. Unfinished components are
// recursive paths without a sufficient guard, so remain explicitly unknown.
std::vector<unsigned> summarize(const Report& report) {
    auto size=report.nodes.size();
    std::vector<unsigned> result(size);
    std::vector<Id> pending(size),head(size,none),next(report.edges.size()),ready;
    for (Id i=0;i<size;++i) result[i]=evidence(report.nodes[i]);
    for (Id i=0;i<report.edges.size();++i) {
        const auto& edge=report.edges[i];
        if (!edge.backward || result[edge.to]) continue;
        ++pending[edge.to];
        next[i]=head[edge.from];
        head[edge.from]=i;
    }
    for (Id i=0;i<size;++i) {
        if (pending[i]) continue;
        if (!result[i]) result[i]=report.nodes[i].value->kind==Kind::parameter?open:opaque;
        ready.push_back(i);
    }
    while (!ready.empty()) {
        auto id=ready.back();
        ready.pop_back();
        for (auto i=head[id];i!=none;i=next[i]) {
            auto to=report.edges[i].to;
            result[to]|=result[id];
            if (!--pending[to]) ready.push_back(to);
        }
    }
    for (Id i=0;i<size;++i)
        if (pending[i] || report.exhausted) result[i]=opaque;
    return result;
}

// Cache only the last owner. A long sequence of reads in the same method
// should not repeatedly decode snapshot strings or allocate a location key.
struct Record {
    std::string text,file,signature;
    Id last=none;

    void number(Id n) {
        char buffer[16];
        auto result=std::to_chars(buffer,buffer+sizeof(buffer),n);
        text.append(buffer,result.ptr);
    }

    void location(Pos pos) {
        text+=R"("line":)";
        number(pos.line);
        text+=R"(,"column":)";
        number(pos.column);
    }

    // Buffer one record only. The CLI can stream the document to a pipe.
    void node(const Snapshot& graph,Id id,const Row& row,unsigned bits) {
        static constexpr Text names[]={"parameter","assignment","read","check","literal","result","return","unknown",
            "member-read","member-write","await","lambda","linq","sink"};
        static_assert(std::size(names)==unsigned(Kind::sink)+1);
        const auto& value=*row.value;
        if (last!=row.key.method) {
            last=row.key.method;
            auto owner=graph.node(last);
            file=R"(,"file":)"+quote(graph.text(owner.file))+",";
            signature=R"(,"method":)"+quote(graph.text(owner.signature))
                +R"(,"methodId":)"+quote(graph.key(last))+R"(,"context":)";
        }
        text=R"({"id":)";
        number(id);
        text+=file;
        location(value.pos);
        text+=R"(,"width":)";
        number(value.width);
        text+=signature;
        number(row.key.context);
        text+=R"(,"kind":")";
        text+=names[unsigned(value.kind)];
        text+=R"(","name":)";
        text+=quote(value.name);
        if (value.castProjection) text+=R"(,"castProjection":true)";
        if (value.http) text+=R"(,"source":"http-binding")";
        if (row.key.after) text+=R"(,"afterCall":true)";
        if (!value.path.empty()) text+=R"(,"member":)"+quote(value.path);
        if (row.key.path=="*") text+=R"(,"contents":true)";
        else if (!row.key.path.empty()) {
            std::string path(row.key.path);
            for (auto at=path.find(".[]");at!=std::string::npos;at=path.find(".[]",at+2))
                path.erase(at,1);
            text+=R"(,"projection":)"+quote(path);
        }
        if (value.kind==Kind::sink) text+=R"(,"candidate":"persistence")";
        if (row.directions&1) {
            text+=R"(,"coverage":")";
            text+=coverage(bits);
            text+='"';
        }
        if (value.guard.line && row.key.path.empty()) {
            text+=R"(,"guard":{)";
            location(value.guard);
            text+='}';
        }
        if (row.guardTarget!=none) {
            text+=R"(,"guardCall":{)";
            location(row.guardCall);
            auto guard=graph.node(row.guardTarget);
            text+=R"(,"method":)"+quote(graph.text(guard.signature));
            text+=R"(,"methodId":)"+quote(graph.key(row.guardTarget))+"}";
        }
        if (row.uncertain) text+=R"(,"incomplete":true,"gap":)"+quote(row.gap);
        if (row.incompleteEffects) text+=R"(,"incompleteEffects":true,"effectGap":)"+quote(row.effectGap);
        text+='}';
    }

    void arc(const Arc& edge) {
        text=R"({"from":)";
        number(edge.from);
        text+=R"(,"to":)";
        number(edge.to);
        text+=R"(,"relation":)";
        text+=quote(edge.relation);
        if (edge.call.line) {
            text+=R"(,"call":{)";
            location(edge.call);
            text+='}';
        }
        text+='}';
    }
};
}

// Serialize a shared graph instead of repeating whole paths for each cursor.
void Report::write(const Snapshot& graph,const Request& request,size_t parsed,std::ostream& out) const {
    auto bits=summarize(*this);
    auto status=exhausted?"budget-exhausted":partial?"partial":"complete";
    out << R"({"status":)" << quote(status) << R"(,"scope":"resolved-calls","parsedFiles":)" << parsed
        << R"(,"visited":)" << visited << R"(,"roots":[)";
    for (size_t i=0;i<roots.size();++i) {
        if (i) out << ',';
        out << R"({"point":)" << quote(request.points[i]) << R"(,"node":)" << roots[i];
        if (request.direction!=Direction::forward)
            out << R"(,"coverage":)" << quote(coverage(bits[roots[i]]));
        out << '}';
    }
    out << R"(],"nodes":[)";
    Record record;
    for (Id i=0;i<nodes.size();++i) {
        if (i) out << ',';
        record.node(graph,i,nodes[i],bits[i]);
        out << record.text;
    }
    out << R"(],"edges":[)";
    bool first=true;
    std::set<std::tuple<Id,Id,Text,Id,Id>> seen;
    for (const auto& edge:edges) {
        if (request.direction==Direction::both &&
            !seen.emplace(edge.from,edge.to,edge.relation,edge.call.line,edge.call.column).second) continue;
        if (!first) out << ',';
        first=false;
        record.arc(edge);
        out << record.text;
    }
    out << "]}\n";
}
}
