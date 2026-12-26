#pragma once
#include "csharp_lexer.hpp"
#include <map>
#include <unordered_map>

namespace ct::cs {
using String = std::string;
struct Parameter {
    View name;
    String type;
    bool optional, extension, variadic;
    unsigned passing=0;
};

// A field or property can supply a receiver type without becoming a graph node.
struct Field {
    String type;
    bool is_static,visible;
    bool lexical=false;
};

struct Method {
    Id id;
    String owner;
    View name;
    std::vector<Parameter> parameters;
    Index begin, end, parent;
    bool constructor, explicit_member, is_static, visible;
    Names generics;
    Id local_block=0;
    bool has_block_locals=false;
    unsigned slot_flags=0;
    String explicit_type{};
};

enum SlotFlag : unsigned { virtual_slot=1, override_slot=2, sealed_slot=4, abstract_slot=8, protected_access=16, public_access=32 };
enum TypeFlag : unsigned { interface_type=1, sealed_type=2, abstract_type=4, value_type=8 };

struct TypeDeclaration {
    Id id;
    String name;
    unsigned flags;
    std::vector<String> parameters,bases;
};

// Connect a qualified type or namespace with the next declared name.
inline String qualify(const String& owner, View name) {
    if (owner.empty()) return String(name);
    return owner + "." + String(name);
}

// Restrict matching to syntactic type contexts. Comparisons also use angle brackets.
struct Unit {
    const File& file;
    Tokens tokens;
    std::unordered_set<String> imports;
    std::unordered_map<Index, Index> locals;
    std::vector<Method> methods;
    Names type_names;
    std::map<String,std::map<View,Field>> fields;
    std::unordered_map<View,std::vector<Index>> local_blocks{};
    std::vector<TypeDeclaration> types{};
    std::map<String,String,std::less<>> aliases{};

    // Expand a using alias only where it occupies the leading type name.
    String type_spelling(String text) const {
        auto end=text.find_first_of(".<[?");
        auto alias=aliases.find(View(text).substr(0,end));
        if (alias==aliases.end() || alias->second.empty()) return text;
        return alias->second+(end==none ? String{} : text.substr(end));
    }

    // Nested blocks may independently declare the same name. Select the
    // innermost brace that encloses this site, including forward references.
    Index local_scope(View name,Index site) const {
        auto found=local_blocks.find(name);
        if (found==local_blocks.end()) return 0;
        if (found->second.size()>256) return none;
        Index nearest=0;
        for (auto block:found->second)
            if (block<site && site<tokens[block].mate) nearest=std::max(nearest,block);
        return nearest;
    }

    View at(Index i) const { return i < tokens.size() ? tokens[i].text : View{}; }
    Index next(Index i) const {
        Index other = tokens[i].mate;
        return other != none && other > i ? other+1 : i+1;
    }

    // Limit generic lookahead so repeated comparison operators cannot force quadratic work.
    Index angles(Index i, Index end) const {
        if (at(i) != "<") return i;
        int depth = 0;
        for (Index j = i; j < end && j-i < 256; ++j) {
            if (at(j) == "<") ++depth;
            if (at(j) == ">" && --depth == 0) return j+1;
            if (at(j) == ";" || at(j) == "{") break;
        }
        return i;
    }

    // Remove trivia while reconstructing compact type spellings.
    String join(Index begin, Index end) const {
        String result;
        for (auto i = begin; i < end; ++i) result += at(i);
        return result;
    }

    // Locate separators outside nested expressions.
    Index stop(Index i, Index end, const Names& markers) const {
        while (i < end && !markers.contains(at(i))) i = next(i);
        return std::min(i, end);
    }

    // Split parameter or argument lists, preserving commas inside closed generic types.
    Index comma(Index i, Index end) const {
        while (i < end && at(i) != ",") {
            Index limit = angles(i, end);
            i = limit == i ? next(i) : limit;
        }
        return std::min(i, end);
    }

    // Keep attributes and modifiers out of the type spelling used for overload selection.
    std::vector<Parameter> parameters(Index open) const {
        static const Names modifiers{"this","out","in","ref","params","scoped","readonly"};
        std::vector<Parameter> result;
        Index end = tokens[open].mate;
        for (Index i = open+1; i < end;) {
            Index limit = comma(i, end);
            Index eq = stop(i, limit, {"="});
            while (i < eq && at(i) == "[") i = next(i);
            bool receiver = at(i) == "this";
            bool variadic = at(i) == "params";
            if (variadic) ++i;
            unsigned passing=0;
            while (i < eq && modifiers.contains(at(i))) {
                if (at(i)=="ref") passing=1;
                if (at(i)=="in") passing=2;
                if (at(i)=="out") passing=3;
                ++i;
            }
            if (i+1 < eq) result.push_back({at(eq-1),type_spelling(join(i,eq-1)),eq<limit,receiver,variadic,passing});
            i = limit+1;
        }
        return result;
    }
};

// Index declarations before resolving any calls, including declarations in later files.
class Declarations {
    Unit& u;
    Graph& graph;
    // A long owner and path can be repeated in thousands of short methods.
    size_t remaining = 32 * 1024 * 1024;

    // Save the physical identifier position even for explicit interface implementations.
    Id emit(Index i, View kind, const String& signature,Index anchor=none) {
        const auto& t = u.tokens[i];
        size_t bytes = u.file.path.size()+signature.size()+t.text.size()+64;
        if (bytes > remaining) throw std::invalid_argument("C# declaration budget exceeded");
        remaining -= bytes;
        Id id = static_cast<Id>(graph.nodes.size());
        const auto& pos=anchor==none ? t : u.tokens[anchor];
        graph.nodes.push_back({u.file.path,pos.line,pos.column,String(t.text),String(kind),signature,"native-csharp"});
        return id;
    }

    // Read the type and name only. Never serialize a field initializer or a
    // property expression, even when it contains nested calls and string literals.
    void field(Index i,Index end,const String& owner,bool in_interface) {
        static const Names modifiers{"public","private","internal","protected","static","readonly",
                                     "const","volatile","required","override","abstract","virtual","new"};
        bool visible=in_interface,is_static=false,hidden=false;
        while (i<end && modifiers.contains(u.at(i))) {
            visible |= u.at(i)=="public" || u.at(i)=="internal";
            hidden |= u.at(i)=="private";
            is_static |= u.at(i)=="static" || u.at(i)=="const";
            ++i;
        }
        if (i+1>=end || !word(u.at(i))) return;
        Index start=i++;
        while (i+1<end && u.at(i)=="." && word(u.at(i+1))) i+=2;
        i=u.angles(i,end);
        if (u.at(i)=="?") ++i;
        if (u.at(i)=="[" && u.at(i+1)=="]") i+=2;
        if (i+1!=end || !word(u.at(i))) return;
        String type=u.join(start,i);
        size_t bytes=type.size()+owner.size()+u.at(i).size()+64;
        if (bytes>remaining) throw std::invalid_argument("C# field budget exceeded");
        remaining-=bytes;
        auto& names=u.fields[owner];
        auto [entry,added]=names.try_emplace(u.at(i));
        // An explicit field wins over a same-named primary parameter.
        if (added || entry->second.lexical) entry->second={std::move(type),is_static,visible && !hidden};
        else entry->second.type.clear();
    }

    // Both ordinary and primary constructors use the same overload signature.
    static String signature(const String& owner,View name,View suffix,const std::vector<Parameter>& args) {
        String result=qualify(owner,name);
        result+=suffix;
        result+='(';
        for (Index k=0;k<args.size();++k) {
            if (k) result+=", ";
            result+=args[k].type;
        }
        result+=')';
        return result;
    }

    // A primary constructor is callable independently of the type node.
    // Only positional records synthesize public properties from its parameters.
    void primary(Index name,Index body,const String& owner,bool record,bool visible) {
        Index open=u.angles(name+1,body);
        if (open>=body || u.at(open)!="(") return;
        auto args=u.parameters(open);
        // Coordinates are unique in CTG1. Anchor the constructor at its
        // opening parenthesis and reserve the identifier for the type.
        Id id=emit(name,"constructor",signature(owner,u.at(name),{},args),open);
        for (auto& p:args) {
            size_t bytes=owner.size()+p.name.size()+p.type.size()+64;
            if (bytes>remaining) throw std::invalid_argument("C# primary parameter budget exceeded");
            remaining-=bytes;
            auto& fields=u.fields[owner];
            fields.try_emplace(p.name,Field{p.type,false,record,!record});
        }
        // Parameter declarations have no executable body. Do not scan
        // the enclosing type's source as calls made by this constructor.
        u.methods.push_back({id,owner,u.at(name),std::move(args),body,body,none,
                             true,false,false,visible,{}});
    }

    // Consume a block, an expression-bodied method or an interface declaration.
    Index method(Index first, Index name, Index open, Index body, Index end,
                 const String& owner, Index parent, int depth, bool in_interface = false,
                 Index local_block = 0) {
        View label = u.at(name);
        View short_owner = View(owner).substr(owner.rfind('.')+1);
        bool ctor = parent == none && label == short_owner;
        bool explicit_member = u.at(name-1) == ".";
        auto args = u.parameters(open);
        auto label_signature=signature(owner,label,u.join(name+1,open),args);
        Index begin = body+1, limit = body, after = body+1;
        if (u.at(body) == "{") {
            limit = u.tokens[body].mate;
            after = limit+1;
        } else if (u.at(body) == "=>") {
            limit = u.stop(begin,end,{";"});
            after = limit+1;
        }
        Id id = emit(name, ctor ? "constructor" : "method", label_signature);
        bool is_static = u.stop(first,name,{"static"}) < name;
        // Interface members are public by default. Unspecified class members are private.
        bool visible = in_interface || u.stop(first,name,{"public","internal"}) < name;
        if (u.stop(first,name,{"private"}) < name) visible = false;
        // A block ordinal shares the flags word with four method modifiers.
        if (local_block>(UINT32_MAX>>4)) throw std::invalid_argument("C# block ordinal too large");
        if (local_block) {
            u.methods[parent].has_block_locals=true;
            u.local_blocks[label].push_back(local_block);
        }
        Method entry{id,owner,label,std::move(args),begin,limit,parent,ctor,explicit_member,
                     is_static,visible,{},Id(local_block)};
        if (parent==none && !ctor && !is_static) {
            if (in_interface || u.stop(first,name,{"virtual"})<name) entry.slot_flags|=virtual_slot;
            if (u.stop(first,name,{"override"})<name) entry.slot_flags|=override_slot;
            if (u.stop(first,name,{"sealed"})<name) entry.slot_flags|=sealed_slot;
            if (u.stop(first,name,{"protected"})<name && u.stop(first,name,{"private"})==name)
                entry.slot_flags|=protected_access;
            if (in_interface || u.stop(first,name,{"public"})<name) entry.slot_flags|=public_access;
            if ((in_interface && u.at(body)==";") || u.stop(first,name,{"abstract"})<name)
                entry.slot_flags|=abstract_slot|virtual_slot;
            if (explicit_member && name>=2) entry.explicit_type=u.type_spelling(String(u.at(name-2)));
        }
        for (Index i = name+2; i < open; ++i)
            if (word(u.at(i))) entry.generics.insert(u.at(i));
        Index index = u.methods.size();
        u.methods.push_back(std::move(entry));
        if (parent != none) u.locals[first] = after;
        if (u.at(body) == "{") local_methods(begin, limit, owner, index, depth+1);
        return after;
    }

    // Only statement-start signatures with bodies introduce a new local caller.
    void local_methods(Index begin, Index end, const String& owner, Index parent, int depth) {
        static const Names excluded{"return","throw","if","else","await","new","yield","using","case"};
        if (depth > 96) throw std::invalid_argument("deep C# declarations");
        std::vector<Index> blocks;
        for (Index i = begin; i < end; ++i) {
            // Only functions in the outer body are visible to all siblings.
            if (u.at(i) == "{") blocks.push_back(i);
            if (u.at(i) == "}" && !blocks.empty()) blocks.pop_back();
            if (!word(u.at(i)) || excluded.contains(u.at(i))) continue;
            if (u.at(i-1) != ";" && u.at(i-1) != "{" && u.at(i-1) != "}") continue;
            Index name = i+1;
            while (name < end && word(u.at(name)) && word(u.at(name+1))) ++name;
            if (u.at(name) == "?" && word(u.at(name+1))) ++name;
            if (!word(u.at(name))) continue;
            Index open = u.angles(name+1,end);
            if (u.at(open) != "(") continue;
            Index body = u.next(open);
            // The generic parameter list may have one or more where clauses.
            if (open > name+1 && u.at(body) == "where") {
                auto limit = std::min(end,body+256);
                body = u.stop(body,limit,{"{","=>",";"});
                if (body == limit) continue;
            }
            if (u.at(body) != "{" && u.at(body) != "=>") continue;
            auto block=blocks.empty() ? 0 : blocks.back();
            i = method(i,name,open,body,end,owner,parent,depth,false,block)-1;
        }
    }

    // A tuple inside a closed generic return type is not a parameter list.
    Index member_header(Index i,Index end,const Names& markers) const {
        while (i<end && !markers.contains(u.at(i))) {
            auto after=u.angles(i,end);
            i=after>i ? after : u.next(i);
        }
        return std::min(i,end);
    }

    // Generic method names precede type parameters, not the opening parenthesis.
    Index method_name(Index first, Index open) const {
        if (u.at(open-1) != ">") return open-1;
        for (Index i = first; i < open; ++i)
            if (u.at(i) == "<" && u.angles(i,open) == open) return i-1;
        return none;
    }

    // Retain the lexical owner and type arguments needed by cross-file binding.
    void capture_type(Id id,Index first,Index key,Index name,Index body,String full,View kind) {
        unsigned flags=0;
        if (kind=="interface") flags|=interface_type|abstract_type;
        if (kind=="struct" || kind=="enum" || (kind=="record" && u.at(key+1)=="struct"))
            flags|=value_type|sealed_type;
        if (u.stop(first,key,{"sealed","static"})<key) flags|=sealed_type;
        if (u.stop(first,key,{"abstract"})<key) flags|=abstract_type;
        TypeDeclaration type{id,std::move(full),flags,{},{}};
        auto begin=u.angles(name+1,body);
        for (auto i=name+2; i+1<begin; ++i)
            if (word(u.at(i)) && u.at(i)!="in" && u.at(i)!="out") type.parameters.emplace_back(u.at(i));
        if (u.at(begin)=="(") begin=u.next(begin);
        if (u.at(begin)==":") {
            auto end=u.stop(begin+1,body,{"where"});
            for (auto part=begin+1; part<end;) {
                auto next=u.comma(part,end);
                auto tail=u.stop(part,next,{"("});
                if (part<tail) type.bases.push_back(u.type_spelling(u.join(part,tail)));
                part=next+1;
            }
        }
        u.types.push_back(std::move(type));
    }

public:
    Declarations(Unit& unit, Graph& output) : u(unit), graph(output) {}

    // Traverse type and namespace blocks in source order. Each suspended
    // frame resumes after its child without consuming the native call stack.
    void scope(Index first, Index limit) {
        struct Scope { Index cursor, end; String owner; bool in_interface; };
        std::vector<Scope> scopes{{first,limit,{},false}};
        static const Names types{"record","class","struct","enum","interface"};
        static const Names header{"namespace","record","class","struct","enum","interface","(","=","=>",";","{"};
        while (!scopes.empty()) {
            auto& [i,end,owner,in_interface]=scopes.back();
            while (i < end && u.at(i) == "[") i = u.next(i);
            if (i < end && u.at(i) == "using") {
                Index semi = u.stop(i,end,{";"});
                // Only a dotted namespace can participate in member lookup.
                // Discard using statements, top-level initializers and aliases.
                bool valid=i+1<semi && word(u.at(semi-1));
                for (Index j=i+1;valid && j<semi;++j)
                    valid=((j-i)%2==1) ? word(u.at(j)) : u.at(j)==".";
                if (valid) u.imports.insert(u.join(i+1,semi));
                else if (i+3<semi && word(u.at(i+1)) && u.at(i+2)=="=") {
                    // Unknown or conflicting aliases cannot select another same-named type.
                    auto alias=u.join(i+3,semi);
                    auto [it,inserted]=u.aliases.try_emplace(String(u.at(i+1)),alias);
                    if (!inserted && it->second!=alias) it->second.clear();
                }
                i = semi+1;
                continue;
            }
            Index key = member_header(i,end,header);
            if (key == end) {
                scopes.pop_back();
                continue;
            }
            View kind = u.at(key);
            // A tuple return type ends before the method name and its parameter list.
            if (kind=="(") {
                auto name=u.next(key);
                if (u.at(name)=="?") ++name;
                auto open=u.angles(name+1,end);
                if (name<end && open<end && word(u.at(name)) && u.at(open)=="(") key=open;
            }
            Index body = u.stop(key,end,{"{",";","=>"});
            if (kind == "namespace" || types.contains(kind)) {
                Index name = key+1;
                if (kind == "record" && (u.at(name) == "class" || u.at(name) == "struct")) ++name;
                if (name >= body || !word(u.at(name))) throw std::invalid_argument("missing C# type");
                String full = qualify(owner,kind == "namespace" ? u.join(name,body) : String(u.at(name)));
                // Allow deeper qualified type names while preserving the
                // namespace and individual type limits. emit() still charges
                // repeated signatures to the same per-file budget.
                if (full.size()>8192 || (kind=="namespace" ? full.size() : u.at(name).size())>4096)
                    throw std::invalid_argument("C# owner name too long");
                if (kind != "namespace") {
                    u.type_names.insert(u.at(name));
                    auto id=emit(name,kind,full);
                    capture_type(id,i,key,name,body,full,kind);
                    if ((kind=="class" || kind=="struct" || kind=="record") &&
                        u.stop(i,key,{"static"})==key)
                        primary(name,body,full,kind=="record",u.stop(i,key,{"abstract"})==key);
                }
                if (u.at(body) == "{" && kind != "enum") {
                    // The root frame is the file. Local function recursion
                    // retains its own, smaller bound in local_methods().
                    if (scopes.size()>512) throw std::invalid_argument("deep C# declarations");
                    i=u.next(body);
                    scopes.push_back({body+1,u.tokens[body].mate,std::move(full),kind=="interface"});
                    continue;
                }
                if (kind == "namespace") owner = std::move(full);
            } else if (kind == "(" && key > i && body < end && !owner.empty()) {
                Index name = method_name(i,key);
                if (name >= i && word(u.at(name)) && u.at(name-1) != "delegate") {
                    i = method(i,name,key,body,end,owner,none,0,in_interface);
                    continue;
                }
            }
            if (!owner.empty() && (kind==";" || kind=="=" || kind=="{" || kind=="=>"))
                field(i,key,owner,in_interface);
            if (u.at(body) == "=>") body = u.stop(body,end,{";"});
            i = body < end ? u.next(body) : end;
        }
    }
};
}
