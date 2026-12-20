// Dependency-free lexical C# analysis. Each linked site is a candidate, never
// compiler evidence. No project load, SDK resolution or runtime dispatch occurs.
// Inheritance, captures, interpolated expressions, file-specific references and
// overload ranking with complex expressions may produce missing or extra links.
#include "test_frameworks.hpp"
#include "methods.hpp"
#include "csharp_facts.hpp"
#include <deque>
#include <limits>

namespace ct::cs {
// Keep numeric categories and opaque literals identical on cold and warm
// runs. The cache sees only spans before the ordinary symbol normalization.
static Tokens tokenize(const File& file,const std::vector<std::string>& defines,Methods* methods) {
    if (!methods) return Lexer(file.text,defines).run();
    auto lex=[&](View body,Id line,Id col) { return Lexer(body,defines,line,col).run(true); };
    auto tokens=methods->tokens.read(file.text,extra::Language::csharp,lex);
    Lexer::normalize(tokens);
    return tokens;
}

// References borrow data from the resolver-owned signature blobs, never file
// text. No lexer ranges or source buffers are needed to rank an overload.
struct Formal {
    View name,type;
    bool optional,extension,variadic;
};
struct Signature {
    Id id,next=UINT32_MAX;
    // The three fields are adjacent in a validated declaration record.
    // One pointer and bounded lengths replace three independent string views.
    const char* start;
    Id owner_bytes,name_bytes,payload_bytes;
    bool constructor,is_static,visible;
    Id local_block;
    Id parent=UINT32_MAX;

    View owner() const { return {start,owner_bytes}; }
    View name() const { return {start+owner_bytes+sizeof(Id),name_bytes}; }
    View payload() const {
        // The name length and the method flags each occupy one word.
        return {start+owner_bytes+sizeof(Id)+name_bytes+sizeof(Id),payload_bytes};
    }
};
using Candidates = std::vector<const Signature*>;
// Repeated references to one large property type borrow its stable declaration
// text. Only the individual call's vector of name/type pairs is temporary.
struct Actual { View name,type; };
using Actuals=std::vector<Actual>;

// Avoid building and retaining an additional qualified-name string per member.
struct Member {
    View owner,name;
    bool operator==(const Member&) const = default;
};
struct MemberHash {
    size_t operator()(const Member& key) const {
        return std::hash<View>{}(key.owner) ^ (std::hash<View>{}(key.name)<<1);
    }
};

// Namespace or enclosing type of a qualified name.
static View scope_name(View owner) {
    Index dot = owner.rfind('.');
    return dot == none ? View{} : owner.substr(0,dot);
}

// Sparse updates still need to distinguish SDK types from project types
// when neither the caller nor a selected target declares the argument type.
struct KnownTypes {
    Names local;
    TypeLookup external;
    bool contains(View name) const {
        return local.contains(name) || (external && external(name));
    }
};

// Lower scores denote closer type matches. Explicit widening rules cover only
// common numeric types. Missing expression types carry the weakest rank.
static int conversion(View actual, const Formal& param, View generics, const KnownTypes& known) {
    static const std::unordered_map<View,Names> widen{
        {"byte",{"short","ushort","int","uint","long","ulong","float","double","decimal"}},
        {"short",{"int","long","float","double","decimal"}},
        {"int",{"long","float","double","decimal"}},
        {"uint",{"long","ulong","float","double","decimal"}},
        {"long",{"float","double","decimal"}},{"float",{"double"}}
    };
    static const Names values{"bool","char","byte","sbyte","short","ushort","int","uint","long",
                              "ulong","float","double","decimal"};
    View wanted = param.type;
    // Collection expressions are target-typed. Compare their elements against
    // each supported target, without manufacturing a concrete array type.
    if (actual.starts_with(collection_prefix)) {
        wanted=element_type(wanted);
        if (wanted.empty()) return -1;
        actual.remove_prefix(collection_prefix.size());
    }
    if (actual.empty()) return 10;
    if (actual == "dynamic") return -1;
    if (wanted == actual) return 0;
    // A UTF-8 literal is a read-only byte span. It cannot fall through
    // to the permissive SDK reference fallback or boxing to object.
    if (actual=="ReadOnlySpan<byte>" || actual=="System.ReadOnlySpan<byte>")
        return wanted=="ReadOnlySpan<byte>" || wanted=="System.ReadOnlySpan<byte>" ? 0 : -1;
    if (actual == "null") return values.contains(wanted) ? -1 : 3;
    Reader names{generics};
    while (!names.empty()) if (names.text()==wanted) return 1;
    if (wanted == "object") return 4;
    if (actual.ends_with("?") && View(actual).substr(0,actual.size()-1) == wanted &&
        !values.contains(wanted)) return 1;
    if (wanted.ends_with("?") && wanted.substr(0,wanted.size()-1) == actual) return 1;
    auto it = widen.find(actual);
    if (it != widen.end() && it->second.contains(wanted)) return 2;
    // Only foreign SDK types may have unknown reference compatibility. Never
    // extrapolate it between two distinct project declarations or onto a receiver.
    if (!known.contains(actual) && !known.contains(wanted) &&
        !values.contains(wanted) && !values.contains(actual) && wanted != "string" && actual != "string"
        && !wanted.ends_with("?") && !actual.ends_with("?") && !param.extension)
        return 10;
    return -1;
}

// Match named and positional arguments exactly once, preserving optional trailing parameters.
static int score(const Signature& method, const Actuals& arguments, const KnownTypes& known) {
    // Decode only signatures that survived name, visibility and receiver filtering.
    Reader data{method.payload()};
    auto count=data.number();
    auto start=data.data;
    for (Id i=0;i<count;++i) data.text();
    auto generics=start.substr(0,start.size()-data.data.size());
    std::vector<Formal> params;
    for (Id remaining=data.number();remaining;--remaining) {
        auto name=data.text(),type=data.text();
        Id flags=data.number();
        params.push_back({name,type,bool(flags&1),bool(flags&2),bool(flags&4)});
    }
    bool variadic=!params.empty() && params.back().variadic && params.back().type.ends_with("[]");
    if (!variadic && arguments.size() > params.size()) return -1;
    std::vector<bool> used(params.size());
    int cost = 0;
    for (Index i = 0; i < arguments.size(); ++i) {
        const Actual& arg = arguments[i];
        Index slot = i;
        if (!arg.name.empty()) {
            slot = 0;
            while (slot < params.size() && params[slot].name != arg.name) ++slot;
        }
        // An explicit array selects the normal form. Expanded params accepts
        // any number of positional elements, each checked independently.
        bool normal=arguments.size()==params.size() && (arg.type==params.back().type ||
                    arg.type=="null" || arg.type.starts_with(collection_prefix));
        if (variadic && !normal && arg.name.empty() && slot>=params.size()-1) {
            if (used.back()) return -1;
            auto element=params.back();
            element.type.remove_suffix(2);
            int rank=conversion(arg.type,element,generics,known);
            if (rank<0) return -1;
            cost+=rank;
            continue;
        }
        if (slot >= params.size() || used[slot]) return -1;
        used[slot] = true;
        int rank = conversion(arg.type,params[slot],generics,known);
        if (rank < 0) return -1;
        cost += rank;
    }
    bool defaults = false;
    for (Index i = 0; i < params.size(); ++i) {
        if (!used[i] && !params[i].optional && !(variadic && i+1==params.size())) return -1;
        defaults |= !used[i];
    }
    return cost*2 + defaults;
}

// Validate local coordinates before converting them to snapshot-global IDs.
static Id global(Id base, Id local, size_t size) {
    if (local>=size || local>=UINT32_MAX-base) throw std::runtime_error("invalid C# declaration ID");
    return base+local;
}

// Extract names as views only when their backing buffer outlives the lookup.
static Names read_names(Reader& data) {
    Names names;
    for (Id remaining=data.number();remaining;--remaining) names.insert(data.text());
    return names;
}

// All retained views point into immutable signature storage. A deque keeps
// short strings stable even when new files arrive and the outer container grows.
class Indexes final : public Resolver {
    std::deque<String> declarations;
    std::deque<Signature> methods;
    // Dense IDs occupy one pointer each. Entries for other providers are null.
    std::vector<Signature*> callers;
    std::vector<Id> heads;
    size_t indexed=0;

    // Chains reuse the caller table. Store one ordinal instead of a separate
    // hash node with duplicate owner and name views for each declaration.
    void link(Signature& method) {
        Id& head=heads[MemberHash{}({method.owner(),method.name()})&(heads.size()-1)];
        method.next=head;
        head=method.id;
    }

    // Rehash only linked members. Locals and explicit implementations stay out.
    void insert_member(Signature& method) {
        if (indexed==heads.size()) {
            std::vector<Id> old(heads.empty()?256:heads.size()*2,UINT32_MAX);
            heads.swap(old);
            for (Id i:old) {
                while (i!=UINT32_MAX) {
                    auto& item=*callers[i];
                    i=item.next;
                    link(item);
                }
            }
        }
        link(method);
        ++indexed;
    }

    std::unordered_map<View,Candidates> extensions;
    std::unordered_map<Id,std::unordered_map<View,Candidates>> locals;
    KnownTypes known;
    struct Value { View type,scope; bool is_static; };
    std::unordered_map<Member,Value,MemberHash> fields;

    // Read one field or method. Keep local functions and extension methods
    // separate from ordinary members for lookup precedence.
    void add_declaration(Reader& data, Id base, size_t count) {
        Id local=data.number();
        if (local==UINT32_MAX) {
            Member key{data.text(),data.text()};
            Value field{data.text(),scope_name(key.owner),bool(data.number())};
            auto [it,inserted]=fields.emplace(key,field);
            if (!inserted) it->second.type={};
            return;
        }
        auto& m=methods.emplace_back();
        m.id=global(base,local,count);
        Id parent=data.number();
        View owner=data.text(),name=data.text();
        m.start=owner.data();
        m.owner_bytes=Id(owner.size());
        m.name_bytes=Id(name.size());
        Id flags=data.number();
        m.constructor=flags&1;
        bool explicit_member=flags&2;
        m.is_static=flags&4;
        m.visible=flags&8;
        m.local_block=flags>>4;
        // Keep a slice of the original compact parameter data instead of
        // allocating two dynamic arrays per method in the global index.
        auto start=data.data;
        for (Id remaining=data.number();remaining;--remaining) data.text();
        Id count_args=data.number();
        bool extension=false;
        for (Id i=0;i<count_args;++i) {
            data.text();
            data.text();
            Id modifiers=data.number();
            if (i==0) extension=modifiers&2;
        }
        size_t bytes=start.size()-data.data.size();
        if (bytes>=UINT32_MAX) throw std::length_error("oversized signature");
        m.payload_bytes=Id(bytes);
        if (m.id>=callers.size()) callers.resize(size_t(m.id)+1);
        if (callers[m.id]) throw std::runtime_error("duplicate C# method ID");
        callers[m.id]=&m;
        if (explicit_member) return;
        if (parent!=UINT32_MAX) {
            m.parent=global(base,parent,count);
            if (m.parent>=m.id) throw std::runtime_error("invalid C# local parent");
            locals[m.parent][m.name()].push_back(&m);
            return;
        }
        insert_member(m);
        if (m.is_static && extension)
            extensions[m.name()].push_back(&m);
    }

    // A deferred field lookup may supply an argument or intermediate receiver.
    // As with method lookup, never pick the first of two applicable imports.
    View value_type(View encoded,const Signature& caller,const Names& imports,String* qualified=nullptr) const {
        if (!encoded.starts_with("@i:") && !encoded.starts_with("@s:")) return encoded;
        auto split=encoded.rfind(':');
        if (split<=3) return {};
        auto owner=encoded.substr(3,split-3),name=encoded.substr(split+1);
        const Value* match=nullptr;
        bool ambiguous=false;
        auto find=[&](View full) {
            auto it=fields.find({full,name});
            if (it==fields.end()) return;
            ambiguous|=match!=nullptr;
            match=&it->second;
        };
        auto scope=scope_name(caller.owner());
        if (owner.find('.')==none) {
            if (!scope.empty()) find(qualify(String(scope),owner));
            if (!match) {
                for (auto space:imports)
                    if (space!=scope) find(qualify(String(space),owner));
            }
        }
        if (!match) find(owner);
        if (!match || ambiguous || match->is_static!=(encoded[1]=='s')) return {};
        // A projected receiver belongs to its declaration's namespace. A local
        // namesake in the caller cannot stand in for that declared type.
        if (qualified && !match->scope.empty() && match->type.find('.')==none &&
            !match->type.empty() && match->type!="dynamic") {
            *qualified=qualify(String(match->scope),match->type);
            return *qualified;
        }
        return match->type;
    }

    // Resolve simple receivers in the enclosing namespace or an explicit import.
    Candidates lookup(const Signature& caller,const Names& imports,View receiver, View name) const {
        Candidates result;
        auto append = [&](View owner) {
            if (heads.empty()) return;
            Id i=heads[MemberHash{}({owner,name})&(heads.size()-1)];
            while (i!=UINT32_MAX) {
                auto* candidate=callers[i];
                if (candidate->owner()==owner && candidate->name()==name) result.push_back(candidate);
                i=candidate->next;
            }
        };
        if (receiver == caller.owner() || receiver.find('.') != none) {
            append(receiver);
            return result;
        }
        // A simple nested type name is resolved in the enclosing type before
        // searching its namespace, including for a primary constructor.
        if (known.local.contains(receiver)) {
            append(qualify(String(caller.owner()),receiver));
            if (!result.empty()) return result;
        }
        auto scope = scope_name(caller.owner());
        if (!scope.empty()) append(qualify(String(scope),receiver));
        if (!result.empty()) return result;
        for (auto& space : imports)
            if (space != scope) append(qualify(String(space),receiver));
        if (result.empty()) append(receiver);
        return result;
    }

    // Search outward for recursive and sibling calls. A static local cannot
    // capture an outer nonstatic function, even if a member shares its name.
    Candidates unqualified(const Signature& caller,const Names& imports,View name,View block) const {
        bool static_boundary=false;
        auto scope=&caller;
        while (scope) {
            auto found=locals.find(scope->id);
            if (found!=locals.end() && found->second.contains(name)) {
                const auto& targets=found->second.at(name);
                bool shadowed=false;
                Candidates visible;
                for (auto target:targets) {
                    if (target->local_block && std::to_string(target->local_block)!=block) continue;
                    shadowed=true;
                    if (!static_boundary || target->is_static) visible.push_back(target);
                }
                if (shadowed) return visible;
            }
            static_boundary|=scope->is_static;
            if (scope->parent==UINT32_MAX) break;
            scope=callers[scope->parent];
        }
        auto options=lookup(caller,imports,caller.owner(),name);
        if (static_boundary) std::erase_if(options, [](auto m) { return !m->is_static; });
        return options;
    }

    // Prefer method-local declarations, then members, then visible extensions.
    Candidates candidates(const Signature& caller,const Names& imports,Lookup kind,
                          View receiver,View name,Actuals& args) const {
        if (kind==Lookup::blocked) return {};
        if (kind==Lookup::constructor) return lookup(caller,imports,name,name);
        if (kind==Lookup::plain) return unqualified(caller,imports,name,receiver);
        auto options=lookup(caller,imports,receiver,name);
        bool static_access=kind==Lookup::type;
        std::erase_if(options, [static_access](auto m) { return static_access!=m->is_static; });
        if (!static_access && options.empty() && extensions.contains(name)) {
            for (auto m:extensions.at(name)) {
                auto space=scope_name(m->owner());
                if (space.empty() || space==scope_name(caller.owner()) || imports.contains(space))
                    options.push_back(m);
            }
            args.insert(args.begin(), Actual{{},receiver});
        }
        return options;
    }

    // Preserve ambiguity and missing targets as unresolved sites. Never use
    // encounter order as a tie-breaker between equally applicable signatures.
    const Signature* choose(const Signature& caller,const Candidates& options,
                         const Actuals& args,bool ctor,Site& site) const {
        const Signature* best = nullptr;
        int lowest = std::numeric_limits<int>::max();
        bool tie = false;
        for (auto m : options) {
            if (m->constructor != ctor || (ctor && m->is_static)) continue;
            if (m->owner() != caller.owner() && !m->visible) continue;
            int cost = score(*m,args,known);
            if (cost < 0 || cost > lowest) continue;
            tie = cost == lowest;
            best = m;
            lowest = cost;
        }
        if (!best || tie) {
            site.reason=tie ? "ambiguous" : "unresolved";
            return nullptr;
        }
        return best;
    }

public:
    explicit Indexes(TypeLookup lookup) { known.external=std::move(lookup); }

    // Only declaration data must survive until the final binding pass.
    void add(View,Id base,const Facts& file) override {
        if (file.declarations.empty()) return;
        Reader data{declarations.emplace_back(file.declarations)};
        known.local.merge(read_names(data));
        while (!data.empty()) add_declaration(data,base,file.nodes.size());
    }

    // Inputs for this file may be discarded immediately after this call.
    void bind(View, Id base, const Facts& file, Graph& graph) const override {
        if (file.references.empty()) return;
        Reader data{file.references};
        auto imports=read_names(data);
        while (!data.empty()) {
            Id local=data.number();
            auto entry=callers.at(global(base,local,graph.nodes.size()));
            if (!entry) throw std::runtime_error("missing C# caller");
            const Signature& caller=*entry;
            Site site{data.number(),data.number(),String(data.text()),"native-candidate"};
            auto kind=static_cast<Lookup>(data.number());
            if (kind>Lookup::type) throw std::runtime_error("invalid C# lookup");
            Actuals args;
            String projected;
            View receiver;
            if (kind!=Lookup::blocked) {
                receiver=value_type(data.text(),caller,imports,&projected);
                if (kind==Lookup::instance && (receiver.empty() || receiver=="dynamic"))
                    kind=Lookup::blocked;
                for (Id remaining=data.number();remaining;--remaining)
                    args.push_back({data.text(),value_type(data.text(),caller,imports)});
            }
            auto options=candidates(caller,imports,kind,receiver,site.name,args);
            auto best=choose(caller,options,args,kind==Lookup::constructor,site);
            if (best) graph.edges.push_back({local,best->id,std::move(site)});
            else graph.nodes[local].unresolved.push_back(std::move(site));
        }
    }
};
}

namespace ct {
// Convert a single file to owned facts. No view into text escapes this call.
Facts scan_csharp(const File& file,const std::vector<std::string>& defines,Methods* methods,bool tests) {
    Facts result;
    try {
        Graph graph;
        cs::Unit unit{file,cs::tokenize(file,defines,methods),{},{},{},{},{}};
        cs::Declarations(unit,graph).scope(0,unit.tokens.size());
        cs::Keys provides,needs;
        result.declarations=cs::signatures(unit,provides,needs);
        Writer references;
        cs::write_names(references,unit.imports);
        for (const auto& method:unit.methods) {
            auto analyze=[&]{ cs::Calls(unit,method,references,needs).run(); };
            // A block ordinal can move after an edit to an earlier method,
            // even if the line and column of this body stay unchanged.
            if (methods && method.parent==cs::none && !method.has_block_locals &&
                method.begin && method.end<unit.tokens.size() &&
                unit.at(method.begin-1)=="{") {
                auto range=MethodRange::span(unit.tokens[method.begin-1],unit.tokens[method.end]);
                size_t limit=64u<<20;
                methods->collect(method.id,range,references,needs,limit,analyze);
                if (references.data.size()>limit) throw std::invalid_argument("C# facts too large");
            } else analyze();
        }
        result.nodes=std::move(graph.nodes);
        if (tests) testing::annotations(file,result,unit.tokens,false);
        result.references=std::move(references.data);
        result.provides.assign(provides.begin(),provides.end());
        result.requires_keys.assign(needs.begin(),needs.end());
    } catch (const std::invalid_argument&) {
        result={};
        result.errors=1;
    }
    return result;
}

// Read the same reference records as bind. Instance calls may fall through
// to an extension method on an unrelated owner, so never narrow those here.
void cs_queries(const Facts& facts,const MethodQuery& emit) {
    Reader data{facts.references};
    if (data.empty()) return;
    for (Id n=data.number();n;--n) data.text();
    while (!data.empty()) {
        data.take(3*sizeof(Id));
        auto name=data.text();
        auto kind=static_cast<cs::Lookup>(data.number());
        if (kind==cs::Lookup::blocked) continue;
        auto receiver=data.text();
        bool qualified=kind==cs::Lookup::type && !receiver.starts_with("@");
        emit(name,qualified?receiver:std::string_view{});
        for (Id n=data.number();n;--n) {
            data.text();
            data.text();
        }
    }
}

std::unique_ptr<Resolver> cs_resolver(TypeLookup lookup) { return std::make_unique<cs::Indexes>(std::move(lookup)); }

// Keep the original batch API. Only compact facts are retained between passes.
void csharp(const std::vector<File>& files, Graph& graph, const std::vector<std::string>& defines) {
    auto resolver=cs_resolver();
    std::vector<Facts> batch;
    size_t start=graph.nodes.size();
    for (const auto& file:files) {
        if (!file.path.ends_with(".cs")) continue;
        auto& facts=batch.emplace_back(scan_csharp(file,defines));
        if (start+facts.nodes.size()>=UINT32_MAX) throw std::length_error("C# node limit");
        resolver->add(file.path,Id(start),facts);
        start+=facts.nodes.size();
        graph.cs_errors+=facts.errors;
    }
    for (auto& file:batch) {
        Graph local;
        local.nodes=std::move(file.nodes);
        Id base=Id(graph.nodes.size());
        resolver->bind({},base,file,local);
        for (auto& node:local.nodes) graph.nodes.push_back(std::move(node));
        for (auto& edge:local.edges) {
            edge.source+=base;
            graph.edges.push_back(std::move(edge));
        }
    }
}
}
