// Dependency-free lexical C# analysis. Each linked site is a candidate, never
// compiler evidence. No project load, SDK resolution or runtime dispatch occurs.
// Lexical type and override facts supply source-backed dispatch candidates.
#include "test_frameworks.hpp"
#include "methods.hpp"
#include "csharp_hierarchy.hpp"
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
    unsigned slot_flags=0;
    View explicit_type;
    SourceFacet facet;
    Id file_base; // First global node of this declaration file, valid for one binding pass.

    View owner() const { return {start,owner_bytes}; }
    View name() const { return {start+owner_bytes+sizeof(Id),name_bytes}; }
    View payload() const {
        // A length prefixes the method name and explicit interface spelling.
        // The two flag words sit between those strings.
        return {start+owner_bytes+name_bytes+explicit_type.size()+4*sizeof(Id),payload_bytes};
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
    // System.ReadOnlySpan<char> has an implicit string conversion. The
    // unqualified spelling is only eligible if no project type shadows it.
    if (actual=="string" && (wanted=="System.ReadOnlySpan<char>" ||
            (wanted=="ReadOnlySpan<char>" && !known.contains("ReadOnlySpan")))) return 1;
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
static int score(const Signature& method,const Actuals& arguments,const KnownTypes& known,
                 const Hierarchy::BoundType& owner) {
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
        params.push_back({name,owner.substitute(type),bool(flags&1),bool(flags&2),bool(flags&4)});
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
class Indexes final : public CsDeclarationSink {
    std::deque<String> declarations;
    std::deque<Signature> methods;
    // Dense IDs occupy one pointer each. Entries for other providers are null.
    std::vector<Signature*> callers;
    std::vector<Id> heads;
    size_t indexed=0;
    mutable Hierarchy hierarchy;
    mutable bool prepared=false;
    std::deque<Names> declaration_imports;
    std::unordered_map<Id,HierarchyType> type_rows;
    std::unordered_map<Member,Candidates,MemberHash> explicit_methods;

    std::unordered_map<String,Id> components,assemblies;
    AssemblyLookup assembly_lookup;

    // Recognize reference assembly aggregate files and their exact sibling
    // source directories. Ordinary ref/, test/ and other paths cannot pair.
    SourceFacet facet(View path) {
        auto slash=path.rfind('/');
        if (slash==none) return {};
        auto directory=path.substr(0,slash);
        auto ref=directory.ends_with("/ref");
        auto split=ref ? directory.size()-4 : path.rfind("/src/");
        if (split==none || !split) return {};
        auto component=path.substr(0,split);
        if (ref) {
            auto name=component.substr(component.rfind('/')+1);
            auto filename=path.substr(slash+1);
            if (!filename.ends_with(".cs") || filename.substr(0,filename.size()-3)!=name) return {};
        }
        auto [entry,_]=components.try_emplace(String(component),Id(components.size()+1));
        auto scope=assembly_lookup ? assembly_lookup(path) : AssemblyScope{};
        Id assembly=0;
        if (!scope.name.empty())
            assembly=assemblies.try_emplace(String(scope.name),Id(assemblies.size()+1)).first->second;
        return {entry->second,assembly,ref,scope.ambiguous};
    }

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
    struct Value { View type,scope; bool is_static; SourceFacet facet; };
    std::unordered_map<Member,Value,MemberHash> fields,reference_fields;

    // Read one field or method. Keep local functions and extension methods
    // separate from ordinary members for lookup precedence.
    void add_declaration(Reader& data,Id base,size_t count,const Names& imports,SourceFacet file_facet) {
        Id local=data.number();
        if (local==type_record) {
            HierarchyType row{global(base,data.number(),count),data.text(),data.number(),{},{},&imports,file_facet};
            for (Id params=data.number();params;--params) row.parameters.push_back(data.text());
            for (Id parents=data.number();parents;--parents) row.bases.push_back(data.text());
            if (!row.bases.empty()) type_rows.emplace(row.id,row);
            hierarchy.add(std::move(row));
            return;
        }
        if (local==UINT32_MAX) {
            Member key{data.text(),data.text()};
            Value field{data.text(),scope_name(key.owner),bool(data.number()),file_facet};
            auto& declarations=file_facet.reference ? reference_fields : fields;
            auto [it,inserted]=declarations.emplace(key,field);
            if (!inserted) it->second.type={};
            return;
        }
        auto& m=methods.emplace_back();
        m.id=global(base,local,count);
        m.file_base=base;
        m.facet=file_facet;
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
        m.slot_flags=data.number();
        m.explicit_type=data.text();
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
        if (explicit_member) {
            explicit_methods[{m.owner(),m.name()}].push_back(&m);
            return;
        }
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
        if (hierarchy.request) hierarchy.request("cs:f:",name);
        const Value* match=nullptr;
        bool ambiguous=false;
        auto find=[&](View full) {
            auto collect=[&](const auto& declarations) {
                auto it=declarations.find({full,name});
                if (it==declarations.end() || !hierarchy.owns_member(full,it->second.facet,caller.facet))
                    return;
                ambiguous|=match!=nullptr;
                match=&it->second;
            };
            collect(fields);
            if (!reference_fields.empty()) collect(reference_fields);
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

    // Read only the exact owner and spelling from the existing member hash index.
    Candidates members(View owner,View name,SourceFacet facet) const {
        Candidates result;
        if (heads.empty()) return result;
        Id i=heads[MemberHash{}({owner,name})&(heads.size()-1)];
        while (i!=UINT32_MAX) {
            auto* candidate=callers[i];
            if (candidate->owner()==owner && candidate->name()==name &&
                hierarchy.owns_member(owner,candidate->facet,facet)) result.push_back(candidate);
            i=candidate->next;
        }
        return result;
    }

    // Resolve simple receivers in the enclosing namespace or an explicit import.
    Candidates lookup(const Signature& caller,const Names& imports,View receiver, View name) const {
        Candidates result;
        auto append = [&](View owner) {
            auto found=members(owner,name,caller.facet);
            result.insert(result.end(),found.begin(),found.end());
        };
        if (receiver == caller.owner() || receiver.find('.') != none) {
            append(receiver);
            return result;
        }
        // A simple nested type name is resolved in the enclosing type before
        // searching its namespace, including for a primary constructor.
        if (hierarchy.request) hierarchy.request("cs:t:",receiver);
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

    // A static self-call can see the exact same signature in a separate
    // reference assembly. Only prefer a declaration in the caller's own file.
    // Keep other overloads, duplicate implementations and external receivers
    // subject to the usual ambiguity rules.
    static void prefer_local_definition(const Signature& caller,Candidates& options) {
        if (options.size()!=2 || !caller.facet.component || caller.facet.reference || caller.facet.ambiguous)
            return;
        auto local=options[0],stub=options[1];
        if (local->facet.reference) std::swap(local,stub);
        if (local->file_base!=caller.file_base || !stub->facet.reference || stub->facet.ambiguous) return;
        if (!local->is_static || !stub->is_static || local->constructor || stub->constructor) return;
        if (local->payload()==stub->payload()) options={local};
    }

    // Search outward for recursive and sibling calls. A static local cannot
    // capture an outer nonstatic function, even if a member shares its name.
    Candidates unqualified(const Signature& caller,const Names& imports,View name,View block,
                           bool* local_shadow=nullptr) const {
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
                if (shadowed) {
                    if (local_shadow) *local_shadow=true;
                    return visible;
                }
            }
            static_boundary|=scope->is_static;
            if (scope->parent==UINT32_MAX) break;
            scope=callers[scope->parent];
        }
        auto options=lookup(caller,imports,caller.owner(),name);
        if (static_boundary) std::erase_if(options, [](auto m) { return !m->is_static; });
        prefer_local_definition(caller,options);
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
                if ((space.empty() || space==scope_name(caller.owner()) || imports.contains(space)) &&
                    hierarchy.owns_member(m->owner(),m->facet,caller.facet))
                    options.push_back(m);
            }
            args.insert(args.begin(), Actual{{},receiver});
        }
        return options;
    }

    // Preserve ambiguity and missing targets as unresolved sites. Never use
    // encounter order as a tie-breaker between equally applicable signatures.
    const Signature* choose(const Signature& caller,const Candidates& options,
                         const Actuals& args,bool ctor,Site& site,Hierarchy::BoundType owner={},
                         bool allow_protected=false) const {
        const Signature* best = nullptr;
        int lowest = std::numeric_limits<int>::max();
        bool tie = false;
        for (auto m : options) {
            if (m->constructor != ctor || (ctor && m->is_static)) continue;
            if (m->owner() != caller.owner() && !m->visible &&
                !(allow_protected && (m->slot_flags&protected_access))) continue;
            auto bound=owner.type && owner.type->name==m->owner() ? owner : Hierarchy::BoundType{};
            int cost = score(*m,args,known,bound);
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

    // Compare the normalized lexical parameter list for a class/interface slot.
    // Unknown method type parameters are excluded until substitution is available.
    bool same_signature(const Signature& left,const Hierarchy::BoundType& lhs,
                        const Signature& right,const Hierarchy::BoundType& rhs) const {
        Reader a{left.payload()},b{right.payload()};
        if (a.number() || b.number()) return false;
        Id count=a.number();
        if (count!=b.number()) return false;
        for (;count;--count) {
            a.text();
            b.text();
            auto x=lhs.substitute(a.text()),y=rhs.substitute(b.text());
            if ((a.number()>>3)!=(b.number()>>3)) return false;
            auto xt=hierarchy.resolve(x,left.owner(),*lhs.type->imports,lhs.type->facet);
            auto yt=hierarchy.resolve(y,right.owner(),*rhs.type->imports,rhs.type->facet);
            if (xt || yt) {
                if (xt.type!=yt.type || xt.arguments!=yt.arguments) return false;
            } else if (x!=y) return false;
        }
        return true;
    }

    // Find the nearest exact member, keeping a same-signature new/hiding member
    // as a barrier even if it does not participate in virtual dispatch.
    const Signature* exact_slot(const Signature& model,const Hierarchy::BoundType& model_owner,
                                const Hierarchy::BoundType& owner,bool* ambiguous=nullptr) const {
        const Signature* result=nullptr;
        for (auto entry:members(owner.type->name,model.name(),owner.type->facet)) {
            if (entry->constructor || entry->is_static || !same_signature(model,model_owner,*entry,owner))
                continue;
            if (result) {
                if (ambiguous) *ambiguous=true;
                return nullptr;
            }
            result=entry;
        }
        return result;
    }

    Id slot_root(const Signature& member,Hierarchy::BoundType owner) const {
        auto current=&member;
        for (size_t depth=0;depth<64;++depth) {
            if (!(current->slot_flags&override_slot))
                return current->slot_flags&virtual_slot ? current->id : UINT32_MAX;
            auto parent=hierarchy.parent(owner);
            const Signature* slot=nullptr;
            while (parent && depth++<64) {
                bool ambiguous=false;
                slot=exact_slot(*current,owner,parent,&ambiguous);
                if (ambiguous || slot) break;
                parent=hierarchy.parent(parent);
            }
            if (!slot || (slot->slot_flags&sealed_slot)) return UINT32_MAX;
            current=slot;
            owner=std::move(parent);
        }
        return UINT32_MAX;
    }

    // Resolve a virtual implementation for one concrete receiver. A new
    // member has a distinct slot and cannot displace an inherited implementation.
    const Signature* effective_slot(const Signature& declared,const Hierarchy::BoundType& owner,
                                    Hierarchy::BoundType receiver,Id root) const {
        for (size_t depth=0;receiver && depth<64;++depth,receiver=hierarchy.parent(receiver)) {
            if (receiver==owner) return &declared;
            auto method=exact_slot(declared,owner,receiver);
            if (method && (method->slot_flags&override_slot) && slot_root(*method,receiver)==root)
                return method;
        }
        return nullptr;
    }

    // An interface maps through the class that explicitly lists it. Subclasses
    // can override that mapped virtual slot, but a same-named new member cannot
    // silently reimplement an inherited interface.
    const Signature* interface_target(const Signature& method,const Hierarchy::BoundType& interface,
                                      Hierarchy::BoundType subtype) const {
        auto owner=subtype;
        const Signature* mapped=nullptr;
        for (size_t depth=0;owner && depth<64;++depth,owner=hierarchy.parent(owner)) {
            if (!hierarchy.declares_interface(owner,interface)) continue;
            auto explicit_entries=explicit_methods.find({owner.type->name,method.name()});
            if (explicit_entries!=explicit_methods.end()) {
                for (auto entry:explicit_entries->second) {
                    auto type=hierarchy.resolve(entry->explicit_type,owner.type->name,*owner.type->imports,owner.type->facet);
                    if (!hierarchy.owns_member(owner.type->name,entry->facet,owner.type->facet) ||
                        type.type!=interface.type || type.arguments!=interface.arguments ||
                        !same_signature(method,interface,*entry,owner)) continue;
                    if (mapped) return nullptr;
                    mapped=entry;
                }
                if (mapped) return mapped;
            }
            for (size_t inherited=0;owner && inherited<64;++inherited,owner=hierarchy.parent(owner)) {
                bool ambiguous=false;
                mapped=exact_slot(method,interface,owner,&ambiguous);
                if (ambiguous || (mapped && !(mapped->slot_flags&public_access))) return nullptr;
                if (mapped) break;
            }
            break;
        }
        if (!mapped) return nullptr;
        Id root=slot_root(*mapped,owner);
        if (root==UINT32_MAX) return mapped;
        return effective_slot(*mapped,owner,subtype,root);
    }

    // Emit existing distinct implementations as inferred candidates. The
    // declared target stays a separate call edge at the same source site.
    void dispatches(Id caller,const Hierarchy::BoundType& receiver,const Hierarchy::BoundType& owner,
                    const Signature& declared,const Site& site,Graph& graph) const {
        if (declared.owner()!=owner.type->name || declared.parent!=UINT32_MAX ||
            (declared.slot_flags&sealed_slot) || (receiver.type->flags&sealed_type)) return;
        bool interface=owner.type->flags&interface_type;
        Id root=interface ? UINT32_MAX : slot_root(declared,owner);
        if (!interface && root==UINT32_MAX) return;
        std::set<Id> emitted;
        bool complete=hierarchy.descendants(receiver,[&](const auto& subtype) {
            if (subtype.type->flags&abstract_type) return;
            auto target=interface ? interface_target(declared,owner,subtype)
                                  : effective_slot(declared,owner,subtype,root);
            if (target && target->id!=declared.id && !(target->slot_flags&abstract_slot))
                emitted.insert(target->id);
        });
        if (!complete) return;
        for (Id target:emitted)
            graph.edges.push_back({caller,target,{site.line,site.column,site.name,"dispatches_to"}});
    }

    // Lookup an inherited interface member only when the nearest level has
    // one applicable declaration. Distinct parents at the same level are ambiguous.
    const Signature* interface_member(const Signature& caller,const Actuals& args,Site& site,
                                      Hierarchy::BoundType& owner) const {
        auto level=hierarchy.interfaces(owner);
        std::vector<Hierarchy::BoundType> seen{owner};
        while (!level.empty() && seen.size()<=128) {
            std::vector<Hierarchy::BoundType> next;
            const Signature* best=nullptr;
            Hierarchy::BoundType declared_owner;
            for (const auto& type:level) {
                if (std::find(seen.begin(),seen.end(),type)!=seen.end()) continue;
                seen.push_back(type);
                auto options=members(type.type->name,site.name,type.type->facet);
                std::erase_if(options,[](auto method){return method->is_static;});
                auto candidate=choose(caller,options,args,false,site,type);
                if (site.reason=="ambiguous" || (candidate && best && (candidate!=best || type!=declared_owner))) {
                    site.reason="ambiguous";
                    return nullptr;
                }
                if (candidate) {
                    best=candidate;
                    declared_owner=type;
                }
                for (auto& parent:hierarchy.interfaces(type)) {
                    if (std::find(seen.begin(),seen.end(),parent)==seen.end() &&
                        std::find(next.begin(),next.end(),parent)==next.end())
                        next.push_back(std::move(parent));
                }
            }
            if (best) {
                owner=std::move(declared_owner);
                return best;
            }
            level=std::move(next);
        }
        return nullptr;
    }

public:
    Indexes(TypeLookup lookup,AssemblyLookup assembly,CsDemand request={}):assembly_lookup(std::move(assembly)) {
        hierarchy.request=std::move(request);
        known.external=std::move(lookup);
    }

    // Only declaration data must survive until the final binding pass.
    void add(View path,Id base,const Facts& file) override {
        add_summary(path,base,Id(file.nodes.size()),file.declarations);
    }

    // Restore ordinals from the pinned directory without retaining node bodies.
    void add_summary(View path,Id base,Id count,const String& bytes) override {
        if (bytes.empty()) return;
        Reader data{declarations.emplace_back(bytes)};
        known.local.merge(read_names(data));
        const auto& imports=declaration_imports.emplace_back(read_names(data));
        auto file_facet=facet(path);
        while (!data.empty()) add_declaration(data,base,count,imports,file_facet);
    }

    // Inputs for this file may be discarded immediately after this call.
    void bind(View, Id base, const Facts& file, Graph& graph) const override {
        if (!prepared) {
            hierarchy.prepare();
            prepared=true;
        }
        for (Id i=0;i<graph.nodes.size();++i) {
            auto type=type_rows.find(base+i);
            if (type==type_rows.end()) continue;
            auto& row=type->second;
            auto canonical=hierarchy.owner(row.name,row.facet);
            if (!canonical || canonical->id!=row.id) continue;
            for (size_t index=0;index<row.bases.size();++index) {
                auto target=hierarchy.resolve_base(row,row.bases[index]);
                if (!hierarchy.related(row,target,index)) continue;
                bool interface=target.type->flags&interface_type;
                auto relation=interface && !(row.flags&interface_type) ? "implements" : "inherits";
                const auto& node=file.nodes[i];
                graph.edges.push_back({i,target.type->id,{node.line,node.column,String(target.type->name),relation}});
            }
        }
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
            if (kind>Lookup::base) throw std::runtime_error("invalid C# lookup");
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
            Hierarchy::BoundType bound;
            if (kind==Lookup::instance || kind==Lookup::type)
                bound=hierarchy.resolve(receiver,caller.owner(),imports,caller.facet);
            else if (kind==Lookup::plain || kind==Lookup::base) {
                bound.type=hierarchy.owner(caller.owner(),caller.facet);
                if (kind==Lookup::base) bound=hierarchy.parent(bound);
            }
            const Signature* best=nullptr;
            auto target_owner=bound;
            bool local_shadow=false;
            bool allow_protected=kind==Lookup::base || (bound && bound.type->name==caller.owner());
            if (kind==Lookup::plain)
                best=choose(caller,unqualified(caller,imports,site.name,receiver,&local_shadow),args,false,site,bound);
            if (!best && bound && !local_shadow && site.reason!="ambiguous") {
                for (size_t depth=0;target_owner && depth<64;++depth) {
                    auto options=members(target_owner.type->name,site.name,target_owner.type->facet);
                    bool only_static=kind==Lookup::type || (kind==Lookup::plain && caller.is_static);
                    if (kind!=Lookup::plain || only_static)
                        std::erase_if(options,[only_static](auto method){ return method->is_static!=only_static; });
                    best=choose(caller,options,args,false,site,target_owner,allow_protected);
                    if (best || site.reason=="ambiguous") break;
                    if (kind==Lookup::instance && (target_owner.type->flags&interface_type)) {
                        best=interface_member(caller,args,site,target_owner);
                        break;
                    }
                    target_owner=hierarchy.parent(target_owner);
                }
            }
            if (!best && kind!=Lookup::base && !local_shadow && site.reason!="ambiguous") {
                // A known receiver may still bind an extension after member lookup.
                auto options=candidates(caller,imports,kind,receiver,site.name,args);
                if (!bound) best=choose(caller,options,args,kind==Lookup::constructor,site);
                else if (kind==Lookup::instance && args.size()>0 && extensions.contains(site.name)) {
                    const auto& eligible=extensions.at(site.name);
                    std::erase_if(options,[&](auto candidate){
                        return std::find(eligible.begin(),eligible.end(),candidate)==eligible.end();
                    });
                    best=choose(caller,options,args,false,site);
                }
            }
            if (best) {
                site.reason="native-candidate";
                graph.edges.push_back({local,best->id,site});
                if (kind!=Lookup::base && bound && target_owner && !best->is_static)
                    dispatches(local,bound,target_owner,*best,site,graph);
            } else graph.nodes[local].unresolved.push_back(std::move(site));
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

std::unique_ptr<Resolver> cs_resolver(TypeLookup lookup,AssemblyLookup assembly) {
    return std::make_unique<cs::Indexes>(std::move(lookup),std::move(assembly));
}

// Missing types may change weak overload conversions. A negative answer
// is provisional until the caller has exhausted the mapped provider set.
std::unique_ptr<CsDeclarationSink> cs_demand_resolver(AssemblyLookup assembly,CsDemand request) {
    auto known=[request](std::string_view name) {
        request("cs:t:",name);
        return false;
    };
    return std::make_unique<cs::Indexes>(known,std::move(assembly),std::move(request));
}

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
