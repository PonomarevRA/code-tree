#include "query.hpp"
#include <algorithm>
#include <cwctype>
#include <ostream>
#include <unordered_set>

namespace ct {
std::string quote(Text text) {
    constexpr char hex[]="0123456789abcdef";
    std::string out;
    out.reserve(text.size()+2);
    out+='"';
    for (unsigned char c:text) {
        if (c<32) {
            out+="\\u00";
            out+=hex[c>>4];
            out+=hex[c&15];
        } else {
            if (c=='"' || c=='\\') out+='\\';
            out+=char(c);
        }
    }
    out+='"';
    return out;
}

// Normalize provider-specific call reasons for every public graph query.
Text edge_relation(Text reason) {
    if (reason.starts_with("user-")) return reason;
    static constexpr Text names[]={"reads","writes","uses","inherits","implements","reads_field",
                                   "writes_field","dispatches_to","includes","imports","contains","depends_on","links",
                                   "entrypoint","configures","registers","watches","jumps_to","may_repeat","triggers","feeds",
                                   "instantiates","conflicts_with","connects","has_pad","references","matches_net",
                                   "sends","receives","invokes","derives","delegates_to","staticcalls",
                                   "emits","applies_modifier","overrides","reverts","creates",
                                   "generated_from","test_case","test_fixture","test_hook","uses_fixture"};
    for (auto name:names) if (reason==name) return name;
    return "calls";
}

namespace {
// Use Unicode simple lowercasing under a UTF-8 C locale. No normalization or expansion.
std::wstring lower(Text text) {
    check_utf8(text);
    std::wstring result;
    while (!text.empty()) {
        unsigned char lead=text.front();
        text.remove_prefix(1);
        unsigned code=lead;
        if (lead>=128) {
            int rest=1+(lead>=224)+(lead>=240);
            code=lead & (63u>>rest);
            for (int j=0;j<rest;++j) {
                code=(code<<6)|(text.front()&63);
                text.remove_prefix(1);
            }
        }
        result.push_back(std::towlower(code));
    }
    return result;
}

// Shared site fields have the same meaning on unresolved and resolved records.
void site(std::ostream& out,const Snapshot& s, Call c) {
    out << R"("line":)" << c.line << R"(,"column":)" << c.column
        << R"(,"name":)" << quote(s.text(c.name)) << R"(,"reason":)" << quote(s.text(c.reason));
}

// Reconstruct public identifiers only for selected edges.
void edge(std::ostream& out,const Snapshot& s, Call c) {
    auto reason=s.text(c.reason);
    auto relation=edge_relation(reason);
    out << R"({"source":)" << quote(s.key(c.source)) << R"(,"target":)" << quote(s.key(c.target))
        << R"(,"relation":)" << quote(relation) << R"(,"evidence":)" << quote(s.text(s.node(c.source).provider)) << ',';
    site(out,s,c);
    out << '}';
}

// Preserve unknown calls on their caller without introducing synthetic vertices.
void vertex(std::ostream& out,const Snapshot& s, Id id) {
    auto n=s.node(id);
    out << R"({"id":)" << quote(s.key(id)) << R"(,"file":)" << quote(s.text(n.file))
        << R"(,"line":)" << n.line << R"(,"column":)" << n.column
        << R"(,"name":)" << quote(s.text(n.name)) << R"(,"kind":)" << quote(s.text(n.kind))
        << R"(,"signature":)" << quote(s.text(n.signature)) << R"(,"provider":)" << quote(s.text(n.provider));
    bool first=true;
    for (size_t j=0;j<n.count;++j) {
        auto c=s.call(n.first+j);
        if (c.target!=unknown) continue;
        out << (first ? R"(,"unresolved":[{)" : ",{");
        first=false;
        site(out,s,c);
        out << '}';
    }
    if (!first) out << ']';
    out << '}';
}

// Export each parallel arc once in caller order.
void dump(std::ostream& out,const Snapshot& s) {
    out << R"({"directed":true,"multigraph":true,"metadata":)" << s.metadata() << R"(,"nodes":[)";
    for (Id i=0;i<s.size();++i) {
        if (i) out << ',';
        vertex(out,s,i);
    }
    out << R"(],"links":[)";
    bool first=true;
    for (Id i=0;i<s.sites();++i) {
        auto c=s.call(i);
        if (c.target==unknown) continue;
        if (!first) out << ',';
        first=false;
        edge(out,s,c);
    }
    out << "]}";
}

struct PathStep {
    Id node, slot;
    size_t parent, depth;
};

// First arrival fixes both the predecessor and the exact parallel site.
// Follow queue indices so reverse steps never change the underlying edge.
std::vector<Id> route(const std::vector<PathStep>& queue) {
    std::vector<Id> slots(queue.back().depth);
    for (size_t i=queue.size()-1;i!=0;i=queue[i].parent)
        slots[queue[i].depth-1]=queue[i].slot;
    return slots;
}

// Resolve the CLI status separately from the length of a successful route.
Text path_status(PathStatus status) {
    switch (status) {
        case PathStatus::found: return "found";
        case PathStatus::no_path: return "no-path";
        case PathStatus::depth_exhausted: return "depth-exhausted";
        case PathStatus::budget_exhausted: return "budget-exhausted";
    }
    throw std::invalid_argument("invalid path status");
}

// Depth-first traversal of containment only. Keep the active path explicit
// so deeply nested input never consumes the C++ call stack.
void tree(std::ostream& out,const Snapshot& s,Id root,size_t limit) {
    struct Frame { Id id,offset; };
    std::vector<Frame> path{{root,0}};
    std::unordered_set<Id> visited{root};
    out<<R"({"rows":[{"depth":0,"node":)";
    vertex(out,s,root);
    out<<'}';
    bool truncated=false;
    while (!path.empty()) {
        auto& frame=path.back();
        auto node=s.node(frame.id);
        if (frame.offset==node.count) {
            path.pop_back();
            continue;
        }
        auto call=s.call(node.first+frame.offset++);
        if (call.target==unknown || s.text(call.reason)!="contains") continue;
        if (!visited.insert(call.target).second) continue;
        if (visited.size()>limit) { truncated=true; break; }
        out<<R"(,{"depth":)"<<path.size()<<R"(,"node":)";
        vertex(out,s,call.target);
        out<<'}';
        path.push_back({call.target,0});
    }
    out<<R"(],"truncated":)"<<(truncated?"true":"false")<<'}';
}

// Fetch one more match than requested to distinguish complete and truncated rows.
void rows(std::ostream& out,const Snapshot& s, Text command,Text key,size_t limit) {
    size_t count=0;
    out << R"({"rows":[)";
    if (command=="search") {
        auto needle=lower(key);
        for (Id i=0;i<s.size();++i) {
            auto n=s.node(i);
            if (lower(s.text(n.name)).find(needle)==Text::npos &&
                lower(s.text(n.signature)).find(needle)==Text::npos) continue;
            if (++count>limit) break;
            if (count>1) out << ',';
            vertex(out,s,i);
        }
    } else {
        auto n=s.node(s.find(key));
        bool reverse=command=="callers";
        size_t len=reverse ? n.incoming : n.count;
        for (size_t j=0;j<len;++j) {
            auto c=s.call(reverse ? s.incoming(n.reverse+j) : n.first+j);
            if (c.target==unknown) continue;
            if (++count>limit) break;
            if (count>1) out << ',';
            edge(out,s,c);
        }
    }
    out << R"(],"truncated":)" << (count>limit ? "true" : "false") << '}';
}
}

// A FIFO queue and one predecessor per visited node bound memory by the
// search budget, independently of the size of the mapped snapshot.
PathResult shortest_path(const Snapshot& graph,Id start,Id goal,PathRequest request) {
    if (start>=graph.size() || goal>=graph.size())
        throw std::invalid_argument("invalid path endpoint");
    if (start==goal) return {PathStatus::found,0,{}};
    std::unordered_set<Id> seen{start};
    std::vector<PathStep> queue{{start,unknown,0,0}};
    size_t examined=0;
    for (size_t i=0;i<queue.size();++i) {
        const auto current=queue[i]; // Enqueuing a neighbor can reallocate the vector.
        auto node=graph.node(current.node);
        size_t outgoing=request.direction==PathDirection::reverse ? 0 : node.count;
        size_t incoming=request.direction==PathDirection::forward ? 0 : node.incoming;
        for (size_t j=0;j<outgoing+incoming;++j) {
            bool reverse=j>=outgoing;
            Id slot=reverse ? graph.incoming(node.reverse+(j-outgoing)) : node.first+j;
            auto call=graph.call(slot);
            if (call.target==unknown) continue;
            if (examined==request.budget) return {PathStatus::budget_exhausted,examined,{}};
            ++examined;
            Id next=reverse ? call.source : call.target;
            if (!seen.insert(next).second) continue;
            // All vertices within the cap are already known when this level
            // is dequeued. A cycle or leaf alone does not truncate a search.
            if (current.depth==request.depth) return {PathStatus::depth_exhausted,examined,{}};
            queue.push_back({next,slot,i,current.depth+1});
            if (next==goal) return {PathStatus::found,examined,route(queue)};
        }
    }
    return {PathStatus::no_path,examined,{}};
}

// Write successful sites in traversal order, retaining the export edge shape.
// A miss or a limit has no route, unlike the empty path from a node to itself.
void write_path(const Snapshot& graph,const PathResult& result,std::ostream& out) {
    out << R"({"status":)" << quote(path_status(result.status))
        << R"(,"examined":)" << result.examined << R"(,"path":)";
    if (result.status!=PathStatus::found) {
        out << "null}";
        return;
    }
    out << '[';
    for (size_t i=0;i<result.slots.size();++i) {
        if (i) out << ',';
        edge(out,graph,graph.call(result.slots[i]));
    }
    out << "]}";
}

// Keep overloads distinct and preserve revision-local order.
void symbol_rows(const Snapshot& graph,const std::vector<Id>& ids,size_t limit,std::ostream& out) {
    out<<R"({"rows":[)";
    for (size_t i=0;i<ids.size() && i<limit;++i) {
        if (i) out<<',';
        vertex(out,graph,ids[i]);
    }
    out<<R"(],"truncated":)"<<(ids.size()>limit?"true":"false")<<"}\n";
}

void query(const Snapshot& s, Text cmd,Text key,Text target,size_t limit,std::ostream& out) {
    if (cmd=="stats") out << s.metadata();
    else if (cmd=="verify") {
        s.verify();
        out << R"({"verified":true})";
    } else if (cmd=="export") dump(out,s);
    else if (cmd=="node") vertex(out,s,s.find(key));
    else if (cmd=="tree") tree(out,s,s.find(key),limit);
    else if (cmd=="path") {
        auto result=shortest_path(s,s.find(key),s.find(target),{PathDirection::forward,limit,limit});
        write_path(s,result,out);
    }
    else if (cmd=="search" || cmd=="callers" || cmd=="callees") rows(out,s,cmd,key,limit);
    else throw std::invalid_argument("unknown command");
    out << '\n';
}
}
