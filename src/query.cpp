#include "query.hpp"
#include "query_page.hpp"
#include <algorithm>
#include <cwctype>
#include <ostream>
#include <sstream>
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

// Both streaming and paged rows start with the same declaration fields.
void vertex_fields(std::ostream& out,const Snapshot& s,Id id,const Vertex& n) {
    out << R"({"id":)" << quote(s.key(id)) << R"(,"file":)" << quote(s.text(n.file))
        << R"(,"line":)" << n.line << R"(,"column":)" << n.column
        << R"(,"name":)" << quote(s.text(n.name)) << R"(,"kind":)" << quote(s.text(n.kind))
        << R"(,"signature":)" << quote(s.text(n.signature)) << R"(,"provider":)" << quote(s.text(n.provider));
}

// Preserve unknown calls on their caller without introducing synthetic vertices.
void vertex(std::ostream& out,const Snapshot& s, Id id) {
    auto n=s.node(id);
    vertex_fields(out,s,id,n);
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
std::vector<Id> route(const std::vector<PathStep>& queue,std::vector<Call>* witnesses) {
    std::vector<Id> slots(queue.back().depth);
    std::vector<Call> path;
    if (witnesses) path.resize(slots.size());
    for (size_t i=queue.size()-1;i!=0;i=queue[i].parent) {
        auto index=queue[i].depth-1;
        slots[index]=queue[i].slot;
        if (witnesses) path[index]=(*witnesses)[i-1];
    }
    if (witnesses) *witnesses=std::move(path);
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

// Return the next matching declaration in snapshot order, or unknown at EOF.
Id next_match(const Snapshot& s,const std::wstring& needle,Id first) {
    for (Id i=first;i<s.size();++i) {
        auto n=s.node(i);
        if (lower(s.text(n.name)).find(needle)!=Text::npos ||
            lower(s.text(n.signature)).find(needle)!=Text::npos) return i;
    }
    return unknown;
}

// Fetch one more match than requested to distinguish complete and truncated rows.
void rows(std::ostream& out,const Snapshot& s, Text command,Text key,size_t limit) {
    size_t count=0;
    out << R"({"rows":[)";
    if (command=="search") {
        auto needle=lower(key);
        for (Id i=next_match(s,needle,0);i!=unknown;i=next_match(s,needle,i+1)) {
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

// A bitmap keeps wide walks contiguous. Avoid clearing it for tiny budgets
// or large snapshots: cap it at 64 KiB and one cache line per possible probe.
// The queue alone determines discovery order and predecessor selection.
class PathVisits {
    size_t words;
    Id start;
    std::vector<uint64_t> bits;
    std::unordered_set<Id> sparse;
public:
    PathVisits(Id nodes,Id start,size_t probes):words(1+(nodes-1)/64),start(start) {
        if (words>8192 || (words+7)/8>probes) words=0;
    }

    // Keep malformed endpoints on the legacy path, where graph.node checks
    // them on dequeue. An invalid edge must never index beyond the bitmap.
    bool first(Id id) {
        if (id==start) return false;
        if (id/64>=words) return sparse.insert(id).second;
        if (bits.empty()) bits.resize(words);
        auto& word=bits[id/64];
        uint64_t mask=uint64_t{1}<<(id%64);
        if (word&mask) return false;
        word|=mask;
        return true;
    }
};

// Keep the original call for each first arrival so writing a bounded route
// never has to reopen a site after the traversal has spent its last probe.
struct PathScan {
    pages::Counts counts;
    size_t maxSites;
    bool exhausted=false;
    // Queue entry i > 0 owns witnesses[i-1]. On success only the route remains.
    std::vector<Call> witnesses;
};

// Share the same queue, seen set and predecessor selection with legacy
// queries. Check the optional probe cap before accessing either site index.
PathResult walk(const Snapshot& graph,Id start,Id goal,PathRequest request,PathScan* scan) {
    if (start>=graph.size() || goal>=graph.size())
        throw std::invalid_argument("invalid path endpoint");
    if (start==goal) return {PathStatus::found,0,{}};
    size_t probes=scan ? std::min(request.budget,scan->maxSites) : request.budget;
    PathVisits seen(graph.size(),start,probes);
    std::vector<PathStep> queue{{start,unknown,0,0}};
    size_t examined=0;
    for (size_t i=0;i<queue.size();++i) {
        const auto current=queue[i]; // Enqueuing a neighbor can reallocate the vector.
        auto node=graph.node(current.node);
        size_t outgoing=request.direction==PathDirection::reverse ? 0 : node.count;
        size_t incoming=request.direction==PathDirection::forward ? 0 : node.incoming;
        for (size_t j=0;j<outgoing+incoming;++j) {
            if (scan && scan->counts.scanned()==scan->maxSites) {
                scan->exhausted=true;
                return {PathStatus::budget_exhausted,examined,{}};
            }
            bool reverse=j>=outgoing;
            Id slot=reverse ? graph.incoming(node.reverse+(j-outgoing)) : node.first+j;
            auto call=graph.call(slot);
            if (scan) scan->counts.observe(call);
            if (call.target==unknown) continue;
            if (examined==request.budget) return {PathStatus::budget_exhausted,examined,{}};
            ++examined;
            Id next=reverse ? call.source : call.target;
            if (!seen.first(next)) continue;
            // All vertices within the cap are already known when this level
            // is dequeued. A cycle or leaf alone does not truncate a search.
            if (current.depth==request.depth) return {PathStatus::depth_exhausted,examined,{}};
            queue.push_back({next,slot,i,current.depth+1});
            if (scan) scan->witnesses.push_back(call);
            if (next==goal) return {PathStatus::found,examined,route(queue,scan ? &scan->witnesses : nullptr)};
        }
    }
    return {PathStatus::no_path,examined,{}};
}
}

// Legacy C++ and C ABI clients retain their original resolved-edge budget.
PathResult shortest_path(const Snapshot& graph,Id start,Id goal,PathRequest request) {
    return walk(graph,start,goal,request,nullptr);
}

// Return a page of declaration fragments. The next offset counts every
// outgoing site, including resolved calls omitted from the unresolved list.
void search_page(const Snapshot& graph,Text key,size_t limit,QueryPage options,std::ostream& out) {
    auto needle=lower(key);
    pages::Cursor cursor(graph,"search",key);
    pages::Position at;
    if (options.cursor.empty()) at.row=next_match(graph,needle,0);
    else at=cursor.decode(options.cursor);
    pages::Page page(cursor,options.maxBytes,R"({"rows":[)");
    pages::Counts counts;
    size_t rows=0;
    while (at.row!=unknown) {
        if (rows==limit) return page.emit(out,counts,"limit");
        Id id=at.row;
        if (id>=graph.size()) throw std::invalid_argument("invalid search cursor node");
        auto node=graph.node(id);
        if (at.offset && at.offset>=node.count) throw std::invalid_argument("invalid search cursor site");
        std::ostringstream fields;
        if (rows++) fields<<',';
        vertex_fields(fields,graph,id,node);
        std::string atom=fields.str();
        bool nested=false;
        do {
            bool probe=at.offset<node.count;
            if (probe) {
                if (counts.scanned()==options.maxSites) return page.emit(out,counts,"sites");
                if (!page.can_probe()) return page.emit(out,counts,"bytes");
                auto call=graph.call(node.first+at.offset++);
                counts.observe(call);
                if (call.target==unknown) {
                    std::ostringstream entry;
                    site(entry,graph,call);
                    atom+=nested ? ",{" : R"(,"unresolved":[{)";
                    atom+=entry.str();
                    atom+='}';
                    nested=true;
                }
            }
            Text close=nested ? "]}]" : "}]";
            if (at.offset==node.count) {
                atom+=nested ? "]}" : "}";
                close="]";
                at={next_match(graph,needle,id+1),0};
            }
            if (!page.append(atom,close,at,counts,true)) return page.emit(out,counts,"bytes",probe);
            atom.clear();
        } while (at.row==id);
    }
    page.emit(out,counts);
}

// A found witness is paged in BFS order. A halted walk has no witness
// and must be retried with an increased traversal limit.
void path_page(const Snapshot& graph,Id start,Id goal,PathRequest request,QueryPage options,std::ostream& out) {
    auto key=std::to_string(start)+":"+std::to_string(goal)+":"+std::to_string(int(request.direction));
    pages::Cursor cursor(graph,"path",key);
    pages::Position at{0,0};
    if (!options.cursor.empty()) at=cursor.decode(options.cursor);
    PathScan scan{{},options.maxSites,false,{}};
    auto result=walk(graph,start,goal,request,&scan);
    Text status=scan.exhausted ? "site-budget-exhausted" : path_status(result.status);
    auto prefix=R"({"status":)"+quote(status)+R"(,"examined":)"+std::to_string(result.examined)+R"(,"path":)";
    if (result.status!=PathStatus::found) {
        pages::Page page(cursor,options.maxBytes,prefix+"null","");
        return page.emit(out,scan.counts,result.status==PathStatus::no_path ? "" : status);
    }
    if (at.row || (at.offset && at.offset>=result.slots.size()))
        throw std::invalid_argument("invalid path cursor");
    pages::Page page(cursor,options.maxBytes,prefix+"[");
    for (Id i=at.offset;i<result.slots.size();++i) {
        std::ostringstream entry;
        if (i!=at.offset) entry<<',';
        edge(entry,graph,scan.witnesses.at(i));
        pages::Position following;
        if (i+1<result.slots.size()) following={0,i+1};
        if (!page.append(entry.str(),"]",following,scan.counts)) return page.emit(out,scan.counts,"bytes");
    }
    page.emit(out,scan.counts);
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
