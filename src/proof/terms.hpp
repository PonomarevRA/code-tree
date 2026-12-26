#pragma once
#include "proof/binding.hpp"

namespace ct::documents::proof {

// A signature and its equation share one owner. Each equation starts
// a new pattern scope. Nested term binders stay hidden conservatively.
inline void Binding::clause(const Row& row) {
    auto hit=locals.find(scopes.back().prefix+String(row.front().name));
    if (hit==locals.end()) { current=missing; return; }
    current=hit->second;
    bound.clear();
    size_t i=1;
    unsigned depth=0;
    for (;i<row.size();++i) {
        auto name=row.text(i);
        if (!depth && name=="=") break;
        if (name=="{" || name=="(" || name=="[") ++depth;
        else if (depth && (name=="}" || name==")" || name=="]")) --depth;
        else if (identifier(name)) bound.insert(name);
    }
    terms(row,i+1);
}

// A Lean match arm introduces variables only up to the next sibling.
// Retain qualified constructors but avoid guessing bare pattern names.
inline size_t Binding::pattern(const Row& row,size_t at,size_t end,size_t depth) {
    size_t arrow=at+1;
    while (arrow<end && row.text(arrow)!="=>" && row.text(arrow)!="|") ++arrow;
    if (arrow==end || row.text(arrow)!="=>") return at;
    auto pos=row[at].pos;
    while (!branches.empty()) {
        const auto& last=branches.back();
        bool sibling=last.line==pos.line ? last.depth>=depth : last.column>=pos.column;
        if (!sibling) break;
        branches.pop_back();
    }
    if (branches.size()>=64) throw Invalid{};
    branches.push_back({pos.line,pos.column,depth,{}});
    for (size_t i=at+1;i<arrow;++i) {
        View name=row.text(i);
        if (name.find('.')!=View::npos) reference(row[i]);
        else if (is_name(name)) branches.back().names.insert(name);
    }
    return arrow;
}

// Give a parenthesized lambda or quantifier its own lifetime. Global
// declaration parameters and section variables survive closing brackets.
inline Binding::Names& Binding::bindings(bool variables,bool parameter) {
    if (variables) return scopes.back().variables;
    if (parameter || language!=Language::lean) return bound;
    if (term_depth) {
        if (nested.empty() || nested.back().depth!=term_depth)
            nested.push_back({term_depth,{}});
        return nested.back().names;
    }
    if (group_depth==0 && logical_group) return quantified;
    if (!branches.empty()) return branches.back().names;
    return bound;
}

// Stop at notation such as ∈, so ∀ x ∈ S binds x and still visits S.
// Tuple patterns used by obtain and rcases may themselves be nested.
inline size_t Binding::bind_names(const Row& row,size_t i,size_t end,Names& names) {
    size_t depth=0;
    while (i<end) {
        auto name=row.text(i);
        if (name=="⟨") ++depth;
        else if (name=="⟩" && depth) --depth;
        else if (is_name(name) && name!="with" && name!="in") names.insert(name);
        else if (name!="_" && !(depth && name==",")) break;
        ++i;
    }
    if (names.size()>65536) throw Invalid{};
    return i;
}

// Keep type ascriptions (f : T) in proof bodies distinct from declaration
// binders. For an explicit binder, skip just the names and visit its type.
inline size_t Binding::group(const Row& row,size_t i,size_t end,bool variables) {
    bool parameter=language!=Language::lean || variables || (header_terms && !term_depth);
    size_t next=i+1;
    if (parameter || group_depth==term_depth) {
        size_t j=next;
        while (j<end && (is_name(row.text(j)) || row.text(j)=="_")) ++j;
        if (j<end && row.text(j)==":")
            next=bind_names(row,next,j,bindings(variables,parameter));
    }
    if (++term_depth>1024) throw Invalid{};
    return next-1;
}

// Resume enclosing binders after a delimited expression. Depth is
// maintained across physical lines within a declaration.
inline void Binding::close_group() {
    if (term_depth) --term_depth;
    while (!branches.empty() && branches.back().depth>term_depth) branches.pop_back();
    while (!nested.empty() && nested.back().depth>term_depth) nested.pop_back();
    if (group_depth>term_depth) group_depth=View::npos;
}

// Recognize declaration, term and tactic binders using only explicit
// syntax. Avoid treating all words following a tactic as references.
inline size_t Binding::binder(const Row& row,size_t i,size_t end,bool variables) {
    auto name=row.text(i);
    if (name=="let" || name=="have" || name=="suffices" || name=="set") {
        if (row.text(i+1)=="⟨") return bind_names(row,i+1,end,bindings(variables,false))-1;
        if (i+1<end && is_name(row.text(i+1))) bindings(variables,false).insert(row[++i].name);
        return i;
    }
    bool logical=name=="∀" || name=="forall" || name=="∃";
    bool quantifier=logical || name=="fun" || name=="λ" ||
                    name=="∑" || name=="∏" || name=="∫" || name=="\\";
    bool tactic=language==Language::lean && (name=="intro" || name=="intros" ||
                name=="obtain" || name=="rintro" || name=="rename_i" ||
                (name=="with" && row.text(i+1)=="⟨"));
    if (quantifier || tactic) {
        if (quantifier) {
            group_depth=term_depth;
            logical_group=logical;
        }
        return bind_names(row,i+1,end,bindings(variables,false))-1;
    }
    if (!variables) {
        bool head=false;
        if (language==Language::lean) {
            if (name=="by" && !term_depth) proof_body=true;
            auto prev=i ? row.text(i-1) : View{};
            bool sequence=prev==">" && i>=3 && row.text(i-2)==";" && row.text(i-3)=="<";
            head=prev=="by" || prev=="·" || sequence || prev=="try" ||
                 (proof_body && (prev==";" || (i==0 && !term_depth)));
        }
        reference(row[i],head && row.text(i+1)!=":=");
    }
    return i;
}

// Match delimiters across continuation rows and reset branch-local names
// at a sibling arm. Section variables are captured without an owner node.
inline void Binding::terms(const Row& row,size_t at,bool variables,size_t end,bool parents) {
    if (current==missing && !variables) return;
    end=std::min(end,row.size());
    if (language==Language::lean && !variables) {
        while (!branches.empty() && branches.back().column>=row.front().pos.column)
            branches.pop_back();
    }
    for (size_t i=at;i<end;++i) {
        auto name=row.text(i);
        // In "extends custom : Parent" the label declares a projection.
        if (parents && !term_depth && row.text(i+1)==":" &&
            (!i || row.text(i-1)=="extends" || row.text(i-1)==",")) continue;
        // A top-level proposition ends before its proof. Its quantifiers
        // must not shadow globals in the body or erase declaration parameters.
        if (!term_depth && name==":=") quantified.clear();
        if (!term_depth && (name==":" || name==":=" || name=="where")) header_terms=false;
        if (term_depth==group_depth && (name=="=>" || name==",")) group_depth=View::npos;
        if (name=="(" || name=="{" || name=="[" || name=="⦃" || name=="⟨")
            i=group(row,i,end,variables);
        else if (name==")" || name=="}" || name=="]" || name=="⦄" || name=="⟩")
            close_group();
        else if (language==Language::lean && name=="|" && !variables)
            i=pattern(row,i,end,term_depth);
        else i=binder(row,i,end,variables);
    }
    if (bound.size()>65536 || scopes.back().variables.size()>65536) throw Invalid{};
}

}
