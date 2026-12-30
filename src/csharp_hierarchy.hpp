#pragma once
#include "csharp_facts.hpp"
#include "csharp_demand.hpp"
#include <optional>

namespace ct::cs {
// Decomposed lexical type spelling. Type arguments are kept independently of
// the declaration identity so two constructed bases cannot share a slot.
struct TypeUse {
    View name;
    std::vector<View> arguments;
};

inline TypeUse type_use(View text) {
    if (text.starts_with("global::")) text.remove_prefix(8);
    if (text.ends_with("?")) text.remove_suffix(1);
    auto first=text.find('<');
    if (first==none || !text.ends_with(">")) return {text,{}};
    TypeUse result{text.substr(0,first),{}};
    size_t depth=0,begin=first+1;
    for (size_t i=begin;i+1<text.size();++i) {
        if (text[i]=='<') ++depth;
        else if (text[i]=='>' && depth) --depth;
        else if (text[i]==',' && depth==0) {
            result.arguments.push_back(text.substr(begin,i-begin));
            begin=i+1;
        }
    }
    result.arguments.push_back(text.substr(begin,text.size()-1-begin));
    return result;
}

// Component ordinals identify exact repository-relative directories. Reference
// surfaces and implementation sources only share an ordinal in sibling trees.
struct SourceFacet {
    Id component=0;
    Id assembly=0;
    bool reference=false,ambiguous=false;
    bool operator==(const SourceFacet&) const = default;
};

struct HierarchyType {
    Id id;
    View name;
    unsigned flags;
    std::vector<View> parameters,bases;
    const Names* imports;
    SourceFacet facet;
};

// Type declarations borrow names from immutable resolver-owned data.
class Hierarchy {
public:
    CsDemand request;
    struct BoundType {
        const HierarchyType* type=nullptr;
        std::vector<View> arguments;
        explicit operator bool() const { return type!=nullptr; }
        bool operator==(const BoundType&) const = default;

        View substitute(View spelling) const {
            for (size_t i=0;i<arguments.size();++i)
                if (type->parameters[i]==spelling) return arguments[i];
            return spelling;
        }
    };

private:
    struct Declarations {
        std::optional<HierarchyType> primary;
        std::unique_ptr<HierarchyType> reference;
    };
    std::map<View,Declarations,std::less<>> types;
    std::unordered_map<Id,std::vector<const HierarchyType*>> children;

    const HierarchyType* matching(View name,size_t arity,SourceFacet facet) const {
        auto declaration=owner(name,facet);
        return declaration && declaration->parameters.size()==arity ? declaration : nullptr;
    }

    // Visit one declaration identity at a time. References and implementations
    // have independent inheritance relationships and graph coordinates.
    void index_children(const HierarchyType& type) {
        for (size_t index=0;index<type.bases.size();++index) {
            auto base=resolve_base(type,type.bases[index]);
            if (related(type,base,index)) children[base.type->id].push_back(&type);
        }
    }

public:
    // Collapse lookup only for the two views of a proven sibling surface.
    // Any third declaration, or a duplicate outside the same component,
    // still makes the qualified name ambiguous.
    void add(HierarchyType type) {
        auto [it,inserted]=types.try_emplace(type.name);
        auto& definitions=it->second;
        auto& primary=definitions.primary;
        if (inserted) {
            primary=std::move(type);
            return;
        }
        if (!definitions.reference && primary && primary->facet.component &&
            primary->facet.component==type.facet.component &&
            primary->facet.reference!=type.facet.reference &&
            !primary->facet.ambiguous && !type.facet.ambiguous &&
            (!primary->facet.assembly || !type.facet.assembly || primary->facet.assembly==type.facet.assembly) &&
            primary->parameters.size()==type.parameters.size() &&
            (primary->flags&(interface_type|value_type))==(type.flags&(interface_type|value_type))) {
            if (primary->facet.reference) std::swap(*primary,type);
            definitions.reference=std::make_unique<HierarchyType>(std::move(type));
            return;
        }
        definitions.reference.reset();
        primary.reset();
    }

    // Unknown and genuinely ambiguous declarations have no hierarchy owner.
    const HierarchyType* owner(View name,SourceFacet facet) const {
        if (request) request("cs:t:",simple_type(name));
        auto found=types.find(name);
        if (found==types.end() || !found->second.primary) return nullptr;
        if (facet.reference && found->second.reference) return found->second.reference.get();
        return &*found->second.primary;
    }

    // A paired stub can contribute methods only in the reference view.
    bool owns_member(View owner,SourceFacet member,SourceFacet requester) const {
        if (request) request("cs:t:",simple_type(owner));
        auto found=types.find(owner);
        if (found==types.end() || !found->second.reference) return true;
        auto declaration=requester.reference ? found->second.reference.get() : &*found->second.primary;
        return declaration->facet==member;
    }

    // Search the lexical owner and enclosing namespaces, then explicit imports.
    BoundType resolve(View spelling,View scope,const Names& imports,SourceFacet facet) const {
        auto use=type_use(spelling);
        auto arity=use.arguments.size();
        if (use.name.empty()) return {};
        if (!spelling.starts_with("global::")) {
            for (auto parent=scope;!parent.empty();) {
                if (auto local=matching(qualify(String(parent),use.name),arity,facet))
                    return {local,std::move(use.arguments)};
                auto dot=parent.rfind('.');
                parent=dot==none ? View{} : parent.substr(0,dot);
            }
        }
        if (auto exact=matching(use.name,arity,facet)) return {exact,std::move(use.arguments)};
        if (spelling.starts_with("global::")) return {};
        const HierarchyType* imported=nullptr;
        for (auto space:imports) {
            auto next=matching(qualify(String(space),use.name),arity,facet);
            if (!next) continue;
            if (imported && imported!=next) return {};
            imported=next;
        }
        return {imported,std::move(use.arguments)};
    }

    BoundType resolve_base(const HierarchyType& derived,View spelling) const {
        // Base headers are resolved in the containing type or namespace rather
        // than inside the class body.
        auto dot=derived.name.rfind('.');
        auto scope=dot==none ? View{} : derived.name.substr(0,dot);
        return resolve(spelling,scope,*derived.imports,derived.facet);
    }

    // The leading base is the only possible class base in valid C#.
    BoundType parent(const BoundType& derived) const {
        if (!derived || (derived.type->flags&(interface_type|value_type)) || derived.type->bases.empty())
            return {};
        auto base=resolve_base(*derived.type,derived.type->bases.front());
        if (!base || (base.type->flags&(interface_type|value_type|sealed_type))) return {};
        for (auto& argument:base.arguments) argument=derived.substitute(argument);
        return base;
    }

    // Resolve closed interface names, carrying the containing type arguments.
    std::vector<BoundType> interfaces(const BoundType& owner) const {
        std::vector<BoundType> result;
        for (auto spelling:owner.type->bases) {
            auto base=resolve_base(*owner.type,spelling);
            if (!base || !(base.type->flags&interface_type)) continue;
            for (auto& argument:base.arguments) argument=owner.substitute(argument);
            result.push_back(std::move(base));
        }
        return result;
    }

    bool declares_interface(const BoundType& owner,const BoundType& expected) const {
        auto pending=interfaces(owner);
        for (size_t i=0;i<pending.size() && pending.size()<=128;++i) {
            if (pending[i]==expected) return true;
            auto parents=interfaces(pending[i]);
            for (auto& item:parents)
                if (std::find(pending.begin(),pending.end(),item)==pending.end())
                    pending.push_back(std::move(item));
        }
        return false;
    }

    // Compute direct relationships after loading every declaration; a subtype
    // can precede its parent in source order or live in a later file.
    void prepare() {
        // Building the reverse map is bookkeeping, not a query for every
        // parent of every unrelated overload. A dispatch requests all
        // direct subtypes from the mapped index at the point of traversal.
        auto deferred=std::move(request);
        request={};
        for (const auto& [_,type]:types) {
            if (type.primary) index_children(*type.primary);
            if (type.reference) index_children(*type.reference);
        }
        request=std::move(deferred);
    }

    bool related(const HierarchyType& derived,const BoundType& base,size_t index) const {
        if (!base || base.type->name==derived.name) return false;
        if (base.type->flags&interface_type) return true;
        return index==0 && !(derived.flags&(interface_type|value_type)) &&
               !(base.type->flags&(sealed_type|value_type));
    }

    template<class Visit> bool descendants(const BoundType& root,Visit visit) const {
        if (!root || (root.type->flags&sealed_type)) return true;
        std::vector<BoundType> pending{root};
        std::unordered_set<const HierarchyType*> seen{root.type};
        for (size_t i=0;i<pending.size();++i) {
            // A provider indexed under its base can introduce another
            // virtual target even when it has no method with this name.
            if (request) {
                auto name=pending[i].type->name;
                request("cs:h:",simple_type(name));
                // CTI021 keeps the qualifier on an unnamespaced base
                // spelled global::T. The resolver strips it before lookup.
                if (name.find('.')==none) request("cs:h:global::",name);
            }
            auto found=children.find(pending[i].type->id);
            if (found==children.end()) continue;
            for (auto child:found->second) {
                // A declaration without a base clause may still shadow a
                // derived type or supply its reference-assembly counterpart.
                if (request) request("cs:t:",simple_type(child->name));
                // Constructed intermediate types require substitution through
                // every ancestor. Only proven direct type arguments enter this branch.
                if (!child->parameters.empty()) continue;
                bool compatible=false;
                for (size_t j=0;j<child->bases.size();++j) {
                    auto base=resolve_base(*child,child->bases[j]);
                    if (related(*child,base,j) && base.type==pending[i].type &&
                        base.arguments==pending[i].arguments) compatible=true;
                }
                if (!compatible || !seen.insert(child).second) continue;
                // Avoid reporting a partial traversal as a complete candidate set.
                if (seen.size()>256) return false;
                BoundType subtype{child,{}};
                visit(subtype);
                pending.push_back(std::move(subtype));
            }
        }
        return true;
    }
};
}
