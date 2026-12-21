#pragma once
#include "csharp_index.hpp"
#include "facts.hpp"
#include "wire.hpp"
#include <set>

namespace ct::cs {
using Variables = std::unordered_map<View,String>;
struct Argument { View name; String type; };
using Arguments = std::vector<Argument>;
using Keys = std::set<String>;
constexpr View collection_prefix="@collection:";
enum class Lookup : Id { blocked, plain, constructor, instance, type, base };
constexpr Id type_record=UINT32_MAX-1;

inline View simple_type(View type) {
    type=type.substr(0,type.find_first_of("<[?"));
    return type.substr(type.rfind('.')+1);
}

inline void hierarchy_key(Keys& keys,View type) {
    auto name=simple_type(type);
    if (!name.empty()) keys.emplace("cs:h:"+String(name));
}

// Canonical order makes equivalent signatures byte-identical across runs.
template<class Set> void write_names(Writer& out, const Set& names) {
    std::vector<View> values(names.begin(), names.end());
    std::sort(values.begin(),values.end());
    out.number(Id(values.size()));
    for (auto value : values) out.text(value);
}

// Only project-visible type names can affect the weak foreign conversion rule.
inline void require_type(Keys& keys,View type) {
    if (type.starts_with(collection_prefix)) type.remove_prefix(collection_prefix.size());
    if (!type.empty()) keys.emplace("cs:t:"+String(type));
}

// Export method signatures, not body ranges. A local function references its
// containing declaration by file-relative ID, independent of indexing order.
inline String signatures(const Unit& unit, Keys& provides, Keys& needs) {
    Writer out;
    write_names(out,unit.type_names);
    for (auto type:unit.type_names) provides.emplace("cs:t:"+String(type));
    write_names(out,unit.imports);
    for (const auto& type:unit.types) {
        out.number(type_record);
        out.number(type.id);
        out.text(type.name);
        out.number(type.flags);
        out.number(Id(type.parameters.size()));
        for (const auto& param:type.parameters) out.text(param);
        out.number(Id(type.bases.size()));
        for (const auto& base:type.bases) {
            out.text(base);
            hierarchy_key(provides,base);
            hierarchy_key(needs,base);
            require_type(needs,simple_type(base));
        }
        if (!type.bases.empty()) {
            hierarchy_key(provides,type.name);
            hierarchy_key(needs,type.name);
        }
    }
    // The reserved ID distinguishes value declarations from real graph nodes.
    for (auto& [owner,fields]:unit.fields) {
        for (auto& [name,field]:fields) {
            if (!field.visible || field.type.empty()) continue;
            provides.emplace("cs:f:"+String(name));
            require_type(needs,field.type);
            out.number(UINT32_MAX);
            out.text(owner);
            out.text(name);
            out.text(field.type);
            out.number(field.is_static);
        }
    }
    for (const auto& m:unit.methods) {
        if (m.parent==none && !m.explicit_member) provides.emplace("cs:m:"+String(m.name));
        out.number(m.id);
        out.number(m.parent==none ? UINT32_MAX : unit.methods[m.parent].id);
        out.text(m.owner);
        out.text(m.name);
        out.number(m.constructor | (m.explicit_member<<1) | (m.is_static<<2) |
                   (m.visible<<3) | (m.local_block<<4));
        out.number(m.slot_flags);
        out.text(m.explicit_type);
        write_names(out,m.generics);
        out.number(Id(m.parameters.size()));
        for (const auto& p:m.parameters) {
            out.text(p.name);
            out.text(p.type);
            out.number(p.optional | (p.extension<<1) | (p.variadic<<2) | (p.passing<<3));
            require_type(needs,p.type);
        }
    }
    return std::move(out.data);
}

// Extract one element type from built-in arrays or common single-argument
// sequences. This does not attempt to infer custom enumerator types.
inline View element_type(View type) {
    if (type.ends_with("[]")) return type.substr(0,type.size()-2);
    auto open=type.find('<');
    if (open==none || !type.ends_with(">")) return {};
    auto owner=type.substr(0,open);
    constexpr View generic_ns="System.Collections.Generic.",system_ns="System.";
    if (owner.starts_with(generic_ns)) owner.remove_prefix(generic_ns.size());
    else if (owner.starts_with(system_ns)) owner.remove_prefix(system_ns.size());
    static const Names sequence{"List","IList","HashSet","IEnumerable","IReadOnlyList","ICollection",
                                "Span","ReadOnlySpan","IReadOnlyCollection"};
    return sequence.contains(owner) ? type.substr(open+1,type.size()-open-2) : View{};
}

// Capture only evidence needed to rebind this file after another file changes.
// All string views in this pass expire before returning to the stream reader.
class Calls {
    const Unit& u;
    const Method& caller;
    Writer& out;
    Keys& needs;
    Variables variables;
    struct Pattern { View name; Index end; };
    std::vector<Pattern> patterns;
    size_t local_bytes = 32 * 1024 * 1024;
    static constexpr size_t reference_limit = 64 * 1024 * 1024;

    // A chain of var aliases can multiply one long inferred type.
    void remember(View name, String type) {
        size_t bytes = type.size()+sizeof(Variables::value_type);
        if (bytes > local_bytes) throw std::invalid_argument("C# local type budget exceeded");
        local_bytes -= bytes;
        variables[name] = std::move(type);
    }

    // Parameters and variables shadow fields. An explicit this never uses a local binding.
    const String* local_type(View name,bool explicit_this=false) const {
        if (!explicit_this) {
            auto it=variables.find(name);
            if (it!=variables.end()) return &it->second;
        }
        auto fields=u.fields.find(caller.owner);
        if (fields==u.fields.end()) return nullptr;
        auto hit=fields->second.find(name);
        if (hit==fields->second.end()) return nullptr;
        if (explicit_this && hit->second.lexical) return nullptr;
        if (caller.is_static && !hit->second.is_static) return nullptr;
        return &hit->second.type;
    }

    // Encode only the declared owner type, dispatch mode and member identifier.
    // A later file may supply the actual property type at binding time.
    String member_type(Index first) const {
        View name=u.at(first+2);
        if (!word(u.at(first)) || u.at(first+1)!="." || !word(name)) return {};
        if (u.at(first)=="this") {
            auto field=local_type(name,true);
            return field && !caller.is_static ? *field : String{};
        }
        auto type=local_type(u.at(first));
        if (type && (type->empty() || *type=="dynamic")) return {};
        needs.emplace("cs:f:"+String(name));
        return (type ? "@i:"+*type : "@s:"+String(u.at(first)))+":"+String(name);
    }

    // Infer only simple expressions. Complex values must not select between overloads.
    String infer(Index i, Index end) const {
        if (i >= end) return {};
        View text = u.at(i);
        if (text == "new" && word(u.at(i+1))) {
            auto limit = u.angles(i+2,caller.end);
            String type = u.join(i+1,limit);
            if (u.at(limit) == "[") type += "[]";
            return type;
        }
        // Retain a symbolic type only. The lexer has erased the literal body.
        if (text=="\"" && end==i+2 && (u.at(i+1)=="u8" || u.at(i+1)=="U8"))
            return "ReadOnlySpan<byte>";
        if (end==i+3) return member_type(i);
        if (text == "-" || text == "+") text = u.at(++i);
        if (i+1 != end || text.empty()) return {};
        if (text == "null") return "null";
        if (text == "true" || text == "false") return "bool";
        if (text.front() == '"') return "string";
        if (text.front() == '\'') return "char";
        if (std::isdigit(static_cast<unsigned char>(text.front()))) {
            switch (std::tolower(static_cast<unsigned char>(text.back()))) {
                case 'm': return "decimal";
                case 'f': return "float";
                case 'l': return "long";
                case 'd': return "double";
                default: return text.find('.') == none ? "int" : "double";
            }
        }
        auto it = variables.find(text);
        return it == variables.end() ? String{} : it->second;
    }

    // Keep a common type only for simple homogeneous items, including
    // spreads of a typed variable. Empty and mixed lists supply shape alone.
    String collection(Index open,Index end) const {
        String common;
        for (Index item=open+1;item<end;) {
            auto limit=u.comma(item,end);
            String type;
            if (limit==item+3 && u.at(item)=="." && u.at(item+1)==".") {
                if (auto source=local_type(u.at(item+2))) type=element_type(*source);
            } else {
                type=infer(item,limit);
            }
            if (type.empty() || type.front()=='@' || (!common.empty() && common!=type))
                return String(collection_prefix);
            common=std::move(type);
            item=limit+1;
        }
        return String(collection_prefix)+common;
    }

    // Infer the element only for a simple collection variable in a foreach header.
    void loop_variable(Index i) {
        if (u.at(i+1) != "(" || u.at(i+4) != "in" || !word(u.at(i+3))) return;
        View name = u.at(i+3);
        if (u.at(i+2) != "var") {
            remember(name,String(u.at(i+2)));
            return;
        }
        auto source = variables.find(u.at(i+5));
        if (source == variables.end() || u.at(i+6) != ")") return;
        auto element=element_type(source->second);
        if (!element.empty()) remember(name,String(element));
    }

    // Only a complete positive list test supplies definite element captures.
    // Stop before the else branch. A slice has its own type, not that of an item.
    void list_pattern(Index i) {
        if (u.at(i+1)!="(" || !word(u.at(i+2)) || u.at(i+3)!="is" || u.at(i+4)!="[") return;
        Index close=u.tokens[i+4].mate;
        if (u.at(close+1)!=")") return;
        Index begin=close+2;
        if (begin>=caller.end) return;
        // Bound lookahead through chains of embedded, unbraced statements.
        Index end=u.at(begin)=="{" ? u.next(begin) : u.stop(begin,std::min(caller.end,begin+256),{";"});
        if (u.at(begin)!="{" && u.at(end)!=";") return;
        if (end>caller.end || (!patterns.empty() && end>patterns.back().end)) return;
        auto source=local_type(u.at(i+2));
        View element=source ? element_type(*source) : View{};
        for (Index item=i+5;item<close;) {
            Index limit=u.comma(item,close);
            if (limit==item+2 && word(u.at(item)) && word(u.at(item+1))) {
                View name=u.at(item+1);
                View type=u.at(item)=="var" ? element : u.at(item);
                if (!type.empty() && type!="not" && name!="_" && !variables.contains(name)) {
                    remember(name,String(type));
                    patterns.push_back({name,end});
                }
            }
            item=limit+1;
        }
    }

    // Preserve typed and inferred local bindings, including nullable and generic forms.
    void local_variable(Index i) {
        Index name = u.angles(i+1,caller.end);
        if (u.at(name) == "?") ++name;
        if (u.at(name) == "[" && u.at(name+1) == "]") name += 2;
        if (!word(u.at(name)) || (u.at(name+1) != "=" && u.at(name+1) != ";")) return;
        String type = u.join(i,name);
        if (type == "var") {
            Index start = name+2;
            type = infer(start, u.at(start+1) == ";" ? start+1 : start+2);
        }
        remember(u.at(name),std::move(type));
    }

    // Keep argument order and explicit names for overload applicability.
    Arguments arguments(Index open) const {
        Arguments result;
        // Check before retaining each inferred type. A long type repeated in a
        // single large call can exceed the entire file budget before emit().
        if (out.data.size() > reference_limit) throw std::invalid_argument("C# facts too large");
        size_t remaining = reference_limit-out.data.size();
        Index end = u.tokens[open].mate;
        for (Index i = open+1; i < end;) {
            Index limit = u.comma(i,end);
            View name;
            if (u.at(i+1) == ":") {
                name = u.at(i);
                i += 2;
            }
            bool list=u.at(i)=="[" && u.next(i)==limit;
            String type=list ? collection(i,limit-1) : infer(i,limit);
            size_t bytes = sizeof(Argument)+name.size()+type.size();
            if (bytes > remaining) throw std::invalid_argument("C# argument budget exceeded");
            remaining -= bytes;
            result.push_back({name,std::move(type)});
            i = limit+1;
        }
        return result;
    }

    // Store one request per physical invocation, including unknown targets.
    void emit(Index i,Lookup lookup,View receiver,const Arguments& args) {
        const auto& token=u.tokens[i];
        out.number(caller.id);
        out.number(token.line);
        out.number(token.column);
        out.text(token.text);
        out.number(static_cast<Id>(lookup));
        if (out.data.size() > reference_limit) throw std::invalid_argument("C# facts too large");
        if (lookup==Lookup::blocked) return;
        needs.emplace("cs:m:"+String(token.text));
        if (lookup!=Lookup::plain) {
            require_type(needs,receiver);
            require_type(needs,simple_type(receiver));
        }
        hierarchy_key(needs,lookup==Lookup::plain || lookup==Lookup::base ? caller.owner : receiver);
        out.text(receiver);
        out.number(Id(args.size()));
        for (const auto& arg:args) {
            out.text(arg.name);
            out.text(arg.type);
            require_type(needs,arg.type);
            // A project declaration can shadow the SDK span used by a
            // candidate signature outside this caller's source file.
            if (arg.type=="string") require_type(needs,"ReadOnlySpan");
        }
        // Long names referenced repeatedly must not amplify a single file forever.
        if (out.data.size() > reference_limit) throw std::invalid_argument("C# facts too large");
    }

    // Resolve the receiver locally. The target method might be declared
    // later in the stream and must be selected against the complete index.
    void call(Index i,Index open) {
        View name=u.at(i);
        if (u.at(i-1)=="new")
            return emit(i,Lookup::constructor,{},arguments(open));
        if (u.at(i-1)!=".") {
            if (variables.contains(name)) return emit(i,Lookup::blocked,{},{});
            // A plain call has no receiver. Carry its enclosing declaration
            // block through the existing text slot for the binding pass.
            auto block=caller.has_block_locals || caller.parent!=none ? u.local_scope(name,i) : 0;
            if (block==none) return emit(i,Lookup::blocked,{},{});
            if (block) return emit(i,Lookup::plain,std::to_string(block),arguments(open));
            return emit(i,Lookup::plain,{},arguments(open));
        }
        Index object=i-2;
        if (u.at(object)=="?") --object;
        // A postfix null suppression keeps the statically declared receiver.
        if (u.at(object)=="!") --object;
        View receiver=u.at(object);
        if (receiver=="base" && !caller.is_static)
            return emit(i,Lookup::base,caller.owner,arguments(open));
        if (!word(receiver) || (receiver=="this" && caller.is_static))
            return emit(i,Lookup::blocked,{},{});
        if (u.at(object-1)==".") {
            if (object<2 || u.at(object-3)==".") return emit(i,Lookup::blocked,{},{});
            auto type=member_type(object-2);
            if (type.empty() || type=="dynamic") return emit(i,Lookup::blocked,{},{});
            return emit(i,Lookup::instance,type,arguments(open));
        }
        auto type=local_type(receiver);
        bool static_access=receiver!="this" && !type;
        if (receiver=="this") receiver=caller.owner;
        else if (type) receiver=*type;
        if (receiver.empty() || receiver=="dynamic") return emit(i,Lookup::blocked,{},{});
        emit(i,static_access ? Lookup::type : Lookup::instance,u.type_spelling(String(receiver)),arguments(open));
    }

    // A switch-expression arm executes in the caller. A nested lambda does not.
    void switch_arms(Index open, std::unordered_set<Index>& arms) const {
        Index end = u.tokens[open].mate;
        bool before_arrow = true;
        for (Index j = open+1; j < end; j = u.next(j)) {
            if (u.at(j) == ",") before_arrow = true;
            if (before_arrow && u.at(j) == "=>") {
                arms.insert(j);
                before_arrow = false;
            }
        }
    }

    // A lambda belongs to a different execution context. Do not attribute deferred calls to this method.
    Index skip_lambda(Index start) const {
        if (u.at(start) == "{") return u.next(start);
        return u.stop(start,caller.end,{";",",",")","}"});
    }

public:
    Calls(const Unit& unit,const Method& method, Writer& writer, Keys& dependencies)
        : u(unit), caller(method), out(writer), needs(dependencies) {}

    // Scan occurrences in source order, including nested invocations, without following control flow.
    void run() {
        static const Names keywords{"if","for","foreach","while","switch","using","lock","catch","fixed","when",
            "default","nameof","sizeof","typeof","checked","unchecked","return","throw","await","delegate","static"};
        std::unordered_set<Index> arms;
        for (auto& p : caller.parameters) remember(p.name,p.type);
        for (Index i = caller.begin; i < caller.end; ++i) {
            while (!patterns.empty() && i>=patterns.back().end) {
                variables.erase(patterns.back().name);
                patterns.pop_back();
            }
            if (auto local = u.locals.find(i); local != u.locals.end()) {
                i = local->second-1;
                continue;
            }
            View text = u.at(i);
            if (text == "switch" && u.at(i+1) == "{") switch_arms(i+1,arms);
            if (text == "=>") {
                if (!arms.contains(i)) i = skip_lambda(i+1)-1;
                continue;
            }
            if (text == "delegate") {
                Index body = u.at(i+1) == "(" ? u.next(i+1) : i+1;
                if (u.at(body) == "{") i = u.next(body)-1;
                continue;
            }
            if (text == "if") list_pattern(i);
            if (text == "foreach") loop_variable(i);
            if (!word(text) || keywords.contains(text)) continue;
            local_variable(i);
            if (text == "var" && u.at(i+1) == "(") continue;
            if (text == "not" && u.at(i-1) == "is") continue;
            Index open = u.angles(i+1,caller.end);
            if (open >= caller.end) continue;
            if (u.at(open) == "(") call(i,open);
            // Object initializers may omit the empty constructor argument list.
            if (u.at(open) == "{" && u.at(i-1) == "new")
                emit(i,Lookup::constructor,{},{});
        }
    }
};
}
