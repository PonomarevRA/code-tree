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
        else if (identifier(name)) bound[name]={};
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
        else if (is_name(name)) branches.back().names[name]={};
    }
    return arrow;
}

// Give a parenthesized lambda or quantifier its own lifetime. Global
// declaration parameters and section variables survive closing brackets.
inline Names& Binding::bindings(bool variables,bool parameter) {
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
        else if (is_name(name) && name!="with" && name!="in") names[name]={};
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
        if (language==Language::lean && !variables && header_terms && !term_depth &&
            scopes.back().members.empty() && row.text(i)=="{" && row.text(j)=="}") {
            // A parameter {Box} hides the global name. In contrast, a
            // "variable {x}" command changes binder style, preserving its type.
            next=bind_names(row,next,j,bindings(variables,parameter));
        } else if (j<end && row.text(j)==":") {
            auto& names=bindings(variables,parameter);
            next=bind_names(row,next,j,names);
            if (language==Language::lean && parameter) {
                auto type=Signature(row,i).binder_type(i,j,end);
                if (!type.empty() && !local_name(type.substr(0,type.find('.')))) {
                    for (size_t k=i+1;k<j;++k) {
                        auto name=row.text(k);
                        if (!is_name(name)) continue;
                        names[name]={type};
                        if (variables) {
                            auto& scope=scopes.back();
                            scope.annotations[name]=annotation(scope,type);
                        }
                    }
                }
            }
        }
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

// A nonrecursive let or have binds its name only after the initializer.
// While reading the annotation and value, the old local or global stays visible.
inline void Binding::local_declaration(const Row& row,size_t i,size_t end,bool variables) {
    auto name=row.text(i);
    auto& names=bindings(variables,false);
    bool annotated=language==Language::lean && &names==&bound && row.text(i+1)==":" &&
                   (row.text(i-1)=="let" || row.text(i-1)=="have");
    if (annotated && (!proof_body || witnesses.outer(row)) && initializing.name.empty()) {
        size_t stop=i+2;
        while (stop<end && row.text(stop)!=":=") ++stop;
        if (stop<end) {
            auto type=Signature(row,i).annotation(i+2,stop);
            if (!type.empty() && !local_name(type.substr(0,type.find('.')))) {
                // A body can align with an inline let, or start to its left.
                initializing={name,type,row[i-1].pos.column};
                return;
            }
        }
    }
    names[name]={};
}

// After ':=', an operator or a branch keyword, the next row is still
// part of the value, even if it starts to the left of the let.
inline bool initializer_end(View last) {
    if (last==")" || last=="]" || last=="}" || last=="⟩" || last=="⦄") return true;
    if (last=="_" || last=="⊤" || last=="⊥") return true;
    // The lexer keeps both .ctor and the projection in (x).field as one token.
    if (last.starts_with('.')) return lean_identifier(last.substr(1));
    if (last=="then" || last=="else" || last=="by" || last=="with" || last=="do") return false;
    return lean_identifier(last) || (!last.empty() && last.front()>='0' && last.front()<='9');
}

// Ignore semicolons in nested groups, tactic combinators and proof blocks.
// Without a clear boundary, an unparenthesized nested let is ambiguous.
inline void Binding::finish_initializer(const Row& row,size_t at) {
    auto token=row.text(at);
    bool next=!at && initializing.can_end && row[at].pos.column<=initializing.indent &&
              token!="else" && token!="then" && token!="|";
    bool separator=token==";" && !initializing.tactic && (!at || row.text(at-1)!="<");
    if (next || separator) {
        bound[initializing.name]={initializing.type};
        initializing={};
    } else if (token=="by") {
        initializing.tactic=true;
    } else if (token=="let" || token=="have") {
        bound[initializing.name]={};
        initializing={};
    }
}

// Check a short, same-line application or an explicit type ascription.
// The ordinary term scanner already visited the head at its own position.
inline void Binding::projected(const Row& row,size_t at) {
    auto field=row[at];
    if (row[at-1].name.data()+1!=field.name.data() || !lean_identifier(field.name.substr(1))) return;
    field.name=field.name.substr(0,field.name.find('.',1));
    size_t begin=at-1,end=at-1,depth=1;
    while (depth && begin && at-begin<=128) {
        View token=row.text(--begin);
        if (token=="(") --depth;
        if (token==")") ++depth;
        if (token==":=") return;
    }
    if (depth) return;
    ++begin;
    View name=row.text(begin);
    if (!lean_identifier(name) || name.find("«")!=View::npos || syntax(name)) return;
    Signature term(row,begin);
    if (row.text(begin+1)==":") {
        View type=term.annotation(begin+2,end);
        if (!type.empty() && !local_name(type.substr(0,type.find('.'))))
            local_member(field,{type},scopes.size());
        return;
    }
    Id arguments=term.positional_arguments(end);
    if (arguments==missing) return;
    auto head=name.substr(0,name.find('.'));
    bool local=!arguments && head==name;
    if (local_name(head,local ? field : Token{})) return;
    lean_environment(field,{},scopes.size());
    out.reference(current,field.pos,field.name,"lean:project:"+String(name),arguments);
}

// Recognize declaration, term and tactic binders using only explicit
// syntax. Avoid treating all words following a tactic as references.
inline size_t Binding::binder(const Row& row,size_t i,size_t end,bool variables) {
    auto name=row.text(i);
    if (name=="let" || name=="have" || name=="suffices" || name=="set") {
        if (row.text(i+1)=="⟨") return bind_names(row,i+1,end,bindings(variables,false))-1;
        if (i+1<end && is_name(row.text(i+1))) local_declaration(row,++i,end,variables);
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
        if (language==Language::lean && i && row.text(i-1)==")" && name.starts_with('.'))
            projected(row,i);
        else reference(row[i],head && row.text(i+1)!=":=");
    }
    return i;
}

// Store only concrete types from the declaration result. The binding
// environment includes lexical ancestors and opens at their original offsets.
inline void Binding::witness_result(const Row& row,size_t at,bool after_colon) {
    auto type=witnesses.result(row,at,after_colon);
    if (type.empty() || local_name(type.substr(0,type.find('.')))) return;
    capture_environment({},scopes.size());
    witnesses.remember(current,type,context.data);
}

// The list can span rows. Ignore its internal tokens until the outer
// bracket closes and the tactic reaches "with x ⟨w, ...⟩".
inline void Binding::filter_witness(const Row& row,size_t at) {
    if (witnesses.active()) {
        auto type=witnesses.consume(row,at);
        if (!type.empty() && !local_name(type.substr(0,type.find('.'))))
            bound[row.text(at+3)]={type,true};
    }
    if (at || row.text(0)!="filter_upwards" || row.text(1)!="[") return;
    View premise=row.text(2);
    if (!lean_identifier(premise) || local_name(premise.substr(0,premise.find('.')))) return;
    auto it=lexical(scopes.back().prefix,premise);
    if (it==locals.end() || it->second==missing || it->second==current) return;
    capture_environment({},scopes.size());
    witnesses.premise(row,it->second,context.data);
}

// Match delimiters across continuation rows and reset branch-local names
// at a sibling arm. Section variables are captured without an owner node.
inline void Binding::terms(const Row& row,size_t at,bool variables,size_t end,bool parents) {
    if (current==missing && !variables) return;
    end=std::min(end,row.size());
    if (language==Language::lean && !variables) {
        witnesses.begin_row(row,proof_body);
        witness_result(row,at,false);
        while (!branches.empty() && branches.back().column>=row.front().pos.column)
            branches.pop_back();
    }
    for (size_t i=at;i<end;++i) {
        auto name=row.text(i);
        if (language==Language::lean && !variables && !term_depth) {
            if (!initializing.name.empty()) finish_initializer(row,i);
            if (header_terms && name==":") witness_result(row,i+1,true);
            if (proof_body && name!="[" && (witnesses.active() || name=="filter_upwards"))
                filter_witness(row,i);
        }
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
    if (!initializing.name.empty() && end)
        initializing.can_end=!term_depth && initializer_end(row.text(end-1));
    if (bound.size()>65536 || scopes.back().variables.size()>65536) throw Invalid{};
}

}
