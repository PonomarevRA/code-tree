#pragma once
#include "proof/tokens.hpp"
#include "proof/opens.hpp"
#include "proof/witnesses.hpp"
#include <algorithm>
#include <unordered_set>

namespace ct::documents::proof {

// Empty type heads still hide outer names. All spellings borrow file tokens.
struct Local {
    View type;
    bool witness=false;
};
using Names=std::unordered_map<View,Local>;

struct Scope {
    String prefix;
    Id owner;
    Id indent;
    bool visible;
    View members;
    Names variables;
    View opened;
    std::unordered_set<View> only;
    size_t import_base=0;
    // Keep the environment at the open, before any later declaration can
    // introduce a nearer namespace with the same spelling.
    struct Open { View name; Id at; };
    std::vector<Open> opens{};
    Id selected_at=0;
    // A later open or declaration must not retype an earlier variable.
    struct Annotation { Id local; size_t opens; View selected; };
    std::unordered_map<View,Annotation> annotations{};
};

struct Import {
    View path,alias;
    bool opened;
};

// Exclude common syntax and implicit prelude names from speculative
// unqualified imports. A matching local definition always takes precedence.
inline bool syntax(View name) {
    static const std::unordered_set<View> ignored{
        "by","do","fun","in","if","then","else","where","with","of","case","match","return",
        "exact","apply","rw","simp","simpa","using","at","from","show","rfl","refl","sorry",
        "Type","Set","Prop","Sort","Nat","Bool","Int","String","True","False","true","false"
    };
    return ignored.contains(name);
}

// Keys combine language, module and exact declaration path. A namespace
// opened in Lean need not have the name of its containing source file.
class Binding {
    std::vector<Import> imports;
    std::unordered_map<String,Id> locals;
    std::unordered_set<View> tails;
    Names bound,quantified;
    FilterWitnesses witnesses;
    struct Initializer {
        View name,type;
        Id indent;
        bool tactic=false,can_end=false;
    };
    Initializer initializing{};
    std::unordered_set<Id> protected_rules;
    std::unordered_map<View,Id> local_spaces;
    bool logical_group=false;
    struct Nested { size_t depth; Names names; };
    std::vector<Nested> nested;
    size_t term_depth=0,group_depth=View::npos;
    bool header_terms=false,proof_body=false;
    std::unordered_map<View,Id> local_tactics;
    struct Branch {
        Id line,column;
        size_t depth;
        Names names;
    };
    std::vector<Branch> branches;
    std::vector<std::pair<Id,Pos>> top;
    struct Pending { Id node=missing; String name; bool visible=false; };
    std::vector<Pending> pending,projections;
    std::unordered_set<Id> parent_fields;

    // Send each lexical environment once per run of terms. Imports are
    // module facts, so references never expand a product of modules and opens.
    String last_scope;
    Writer context;
    void capture_environment(View opened,size_t depth,size_t limit=View::npos) {
        context.data="lean:scope:";
        context.text(scopes[depth-1].prefix);
        for (size_t i=0;i<depth;++i) {
            const auto& scope=scopes[i];
            size_t count=scope.opens.size();
            if (i+1==depth) count=std::min(count,limit);
            for (size_t j=0;j<count;++j) {
                auto [name,at]=scope.opens[j];
                if (context.data.size()>32768) throw Invalid{};
                context.text(scope.prefix);
                context.text(name);
                context.number(at);
            }
        }
        if (!opened.empty()) {
            for (size_t i=depth;i;--i) {
                const auto& scope=scopes[i-1];
                if (scope.opened!=opened) continue;
                context.text(scope.prefix);
                context.text(opened);
                context.number(scope.selected_at);
                break;
            }
        }
    }

    // Replay a new environment before its first reference only.
    void lean_environment(Token token,View opened,size_t depth,size_t limit=View::npos) {
        capture_environment(opened,depth,limit);
        if (last_scope!=context.data) {
            out.reference(current,token.pos,{},context.data);
            last_scope=context.data;
        }
    }

    // A receiver is local to the declaration, so only its first member
    // can supply an edge. Later projections require another inferred type.
    void local_member(Token token,Local local,size_t depth,size_t limit=View::npos) {
        auto type=local.type;
        auto dot=token.name.find('.');
        if (type.empty() || dot==View::npos || token.name.find("«")!=View::npos) return;
        auto member=token.name.substr(0,token.name.find('.',dot+1));
        View opened;
        if (type.find('.')==View::npos) {
            for (size_t i=depth;i;--i) {
                const auto& scope=scopes[i-1];
                if (scope.opened.empty() || !scope.only.contains(type)) continue;
                opened=scope.opened;
                break;
            }
        }
        lean_environment(token,opened,depth,limit);
        // Witness uses already contributed qualified misses before their
        // type became known. Preserve unknown sites in the same reports.
        String key=local.witness && !imports.empty() ? "lean:witness:" : "lean:typed:";
        out.reference(current,token.pos,member,key.append(type));
    }

    // Global names retain their original lexical and tactic fallback modes.
    void lean_import(Token token,View opened,bool selective,bool tactic) {
        if (syntax(token.name) && !tails.contains(token.name.substr(token.name.rfind('.')+1))) {
            // A reserved keyword may have a named tactic rule. Never fall
            // back to a library term just because it has that spelling.
            if (tactic) out.reference(current,token.pos,token.name,"lean:syntax-use");
            return;
        }
        lean_environment(token,opened,scopes.size());
        bool explicit_name=selective || token.name.find('.')!=View::npos;
        View mode=explicit_name ? "lean:use" : "lean:try";
        if (imports.empty()) mode="lean:dot";
        if (tactic) mode="lean:tactic";
        out.reference(current,token.pos,token.name,String(mode));
    }

    // Agda and Idris have named modules and explicit aliases. A second
    // applicable module makes an unqualified name unsafe to guess.
    void imported(Token token,View opened) {
        auto name=token.name;
        View path,target;
        for (auto item:imports) {
            if (name.size()<=item.alias.size() || !name.starts_with(item.alias) ||
                name[item.alias.size()]!='.') continue;
            if (!path.empty()) return;
            path=item.path;
            target=name.substr(item.alias.size()+1);
        }
        if (path.empty() && !syntax(name)) {
            for (auto item:imports) {
                if (!item.opened && item.alias!=opened) continue;
                if (!path.empty()) return;
                path=item.path;
                target=name;
            }
        }
        if (!path.empty() && !target.empty())
            out.use(current,token.pos,token.name,"uses:"+domain+String(path)+":"+String(target));
    }

    // Search nearest enclosing namespaces, including intermediate ancestors
    // of "namespace A.B". A duplicate key terminates the search as ambiguous.
    auto lexical(View prefix,View name) const {
        if (language==Language::lean && name.starts_with("_root_.")) {
            prefix={};
            name.remove_prefix(7);
        }
        String key;
        for (;;) {
            key.assign(prefix).append(name);
            auto hit=locals.find(key);
            if (hit!=locals.end() || prefix.empty() || language!=Language::lean) return hit;
            prefix.remove_suffix(1);
            prefix=prefix.substr(0,prefix.rfind('.')+1);
        }
    }

    // Files without imports bind against declarations already in this file.
    // Use the same namespace expansion as the cross-module resolver.
    bool opened_local(Token token,View selective) {
        proofs::OpenPaths paths;
        auto add=[&](View prefix,View path,Id at) {
            paths.add(prefix,path,[&](View key) {
                auto it=local_spaces.find(key);
                return it!=local_spaces.end() && it->second<=at;
            });
        };
        for (const auto& scope:scopes)
            for (auto [path,at]:scope.opens) add(scope.prefix,path,at);
        if (!selective.empty()) {
            for (auto it=scopes.rbegin();it!=scopes.rend();++it) {
                if (it->opened!=selective) continue;
                add(it->prefix,selective,it->selected_at);
                break;
            }
        }
        Id target=missing;
        bool conflict=false;
        paths.each(token.name,[&](const String& key) {
            auto hit=locals.find(key);
            if (hit==locals.end()) return true;
            if (token.name.find('.')==View::npos && protected_rules.contains(hit->second)) return true;
            if (hit->second==missing || (target!=missing && target!=hit->second)) conflict=true;
            target=hit->second;
            return !conflict;
        });
        if (!conflict && target!=missing && target!=current)
            out.local_link(current,target,token.pos,"uses");
        return conflict || target!=missing;
    }

    // An ambiguous or recursive local stops fallback to imports too.
    bool local_reference(View prefix,Token token) {
        auto local=lexical(prefix,token.name);
        if (local==locals.end()) return false;
        if (token.name.find('.')==View::npos && protected_rules.contains(local->second)) return false;
        if (local->second!=missing && local->second!=current)
            out.local_link(current,local->second,token.pos,"uses");
        return true;
    }

    // Freeze opens at an annotation. A later declaration can still
    // change the lexical target, so check its identity before replay.
    Scope::Annotation annotation(const Scope& scope,View type) const {
        auto found=lexical(scope.prefix,type);
        Id id=found==locals.end() ? missing : found->second;
        return {id,scope.opens.size(),scope.opened};
    }

    // Use only opens preceding the variable. A changed selective open
    // cannot be reconstructed safely from the current selector list.
    void section_member(Token token,View head,Local local,size_t depth) {
        if (local.type.empty() || token.name.find('.')==View::npos) return;
        const auto& scope=scopes[depth-1];
        auto saved=scope.annotations.find(head);
        if (saved==scope.annotations.end()) return;
        // Parameters on the structure header precede entry into its body.
        if (!scope.members.empty()) --depth;
        auto now=annotation(scopes[depth-1],local.type);
        const auto& old=saved->second;
        if (old.local!=now.local || old.opens>now.opens || old.selected!=now.selected) return;
        local_member(token,local,depth,old.opens);
    }

    // Term binders hide outer receiver types even when the inner type
    // is unknown. Preserve the defining namespace for section variables.
    bool local_name(View head,Token token={}) {
        if (quantified.contains(head)) return true;
        for (const auto& group:nested)
            if (group.names.contains(head)) return true;
        for (const auto& branch:branches)
            if (branch.names.contains(head)) return true;
        if (auto it=bound.find(head);it!=bound.end()) {
            if (language==Language::lean) local_member(token,it->second,scopes.size());
            return true;
        }
        for (size_t depth=scopes.size();depth;--depth) {
            const auto& vars=scopes[depth-1].variables;
            auto it=vars.find(head);
            if (it==vars.end()) continue;
            section_member(token,head,it->second,depth);
            return true;
        }
        return false;
    }

    // Only unbound names can refer to a global path or opened declaration.
    void reference(Token token,bool tactic=false) {
        View name=token.name,head=name.substr(0,name.find('.'));
        if (!is_name(name) || local_name(head,token)) return;
        View opened;
        bool selective=false;
        // A suffix miss rules out every local expansion without allocating
        // the cartesian product of namespaces and opened paths.
        bool possible=tails.contains(name.substr(name.rfind('.')+1));
        for (auto scope=scopes.rbegin();scope!=scopes.rend();++scope) {
            if (possible && language!=Language::lean && local_reference(scope->prefix,token)) return;
            if (opened.empty() && (scope->only.empty() || scope->only.contains(head))) {
                opened=scope->opened;
                selective=!scope->only.empty();
            }
        }
        if (name.find('.')!=View::npos || opened=="_") { opened={}; selective=false; }
        // Rank all visible candidates together. A local in the outer
        // namespace need not win over a closer imported declaration.
        if (language==Language::lean) {
            tactic=tactic && name.find('.')==View::npos;
            if (!imports.empty()) { lean_import(token,opened,selective,tactic); return; }
            if (tactic) {
                auto it=local_tactics.find(name);
                if (it!=local_tactics.end()) {
                    if (it->second!=missing) out.local_link(current,it->second,token.pos,"uses");
                    return;
                }
            }
            if (possible && local_reference(scopes.back().prefix,token)) return;
            if (!possible || (!name.starts_with("_root_.") && opened_local(token,opened))) return;
            // Local-only files still need the signature index for a dot
            // fallback, but historically do not publish speculative misses.
            if (name.find('.')!=View::npos) lean_import(token,opened,selective,false);
            return;
        }
        imported(token,opened);
    }

protected:
    Output& out;
    Language language;
    bool modular=false;
    String dialect,domain,module;
    Id current=missing;
    std::vector<Scope> scopes;

    // The local replay inserts the same unique keys in source order.
    Id locals_count() const { return Id(locals.size()); }

    // Agda identifiers may begin with operators. Exclude syntax tokens,
    // literal numerals and isolated notation when recording references.
    bool is_name(View name) const {
        if (language==Language::lean) return lean_identifier(name);
        if (identifier(name)) return true;
        return language==Language::agda && name.size()>1 && name.front()!='.' &&
               name!="->" && name!="=>" && name!=":=" && name!="∀" && name!="λ" &&
               name!="→" && name!="←" && name!="∃" && name!="⇒" &&
               name.find_first_not_of("0123456789")!=View::npos;
    }

    // Imports declared in nested modules must expire with their lexical scope.
    void push(Scope scope) {
        scope.import_base=imports.size();
        scopes.push_back(std::move(scope));
    }

    void leave() {
        imports.resize(scopes.back().import_base);
        scopes.pop_back();
    }

    // For Lean the caller supplies paths relative to a source root.
    // Agda and Idris can override this fallback with their module header.
    Binding(Output& output,Language lang,View path):out(output),language(lang) {
        switch (lang) {
        case Language::lean: dialect="lean"; break;
        case Language::agda: dialect="agda"; break;
        case Language::idris: dialect="idris"; break;
        }
        domain=dialect+":";
        // A common Lake source root is src/. Keep other prefixes exact.
        if (language==Language::lean && path.starts_with("src/")) path.remove_prefix(4);
        module=path.substr(0,path.rfind('.'));
        std::replace(module.begin(),module.end(),'/','.');
        scopes.push_back({{},missing,0,lang!=Language::idris,{},{},{},{}});
    }

    // Reserve real declaration positions first. Add the synthetic module last.
    Id add(Token token,View kind) {
        auto id=out.node(token.pos,token.name,dialect+"-"+String(kind));
        auto owner=scopes.back().owner;
        if (owner==missing) top.emplace_back(id,token.pos);
        else out.local_link(owner,id,token.pos,"contains");
        return id;
    }

    // Reserve both qualified and ordinary constructor names for languages
    // that bring data constructors directly into the enclosing namespace.
    View expose(const String& name,bool visible) {
        auto [it,ok]=locals.emplace(name,current);
        if (!ok) it->second=missing;
        else if (language==Language::lean && imports.empty())
            proofs::namespace_prefixes(it->first,[this](View path) { local_spaces.try_emplace(path,locals_count()); });
        // Replay the local declaration at its point of introduction,
        // including private names. This key is not an export.
        if (language==Language::lean)
            out.reference(current,{1,1},{},"lean:local:"+name);
        if (visible) {
            if (language==Language::lean) out.define(current,"lean:blueprint:"+name);
            else out.define(current,"uses:"+domain+module+":"+name);
        }
        return it->first;
    }

    // Syntax keys are deliberately outside the term namespace. Private
    // rules participate only in the local source-order replay.
    void publish_tactic(Token token,bool visible) {
        Id saved=current;
        current=add(token,"tactic");
        expose("#tactic:"+String(token.name),visible);
        if (imports.empty()) {
            auto [it,unique]=local_tactics.emplace(token.name,current);
            if (!unique) it->second=missing;
        }
        current=saved;
    }

    // Generated spellings need the same namespace rules as written names.
    String qualified(View name) const {
        if (language==Language::lean && name.starts_with("_root_.")) return String(name.substr(7));
        return scopes.back().prefix+String(name);
    }

    // Link the generated declaration to its source. Return its ID for
    // signature metadata, or missing when an explicit theorem wins.
    Id publish_generated(Token token,bool visible,bool restricted=false) {
        auto name=qualified(token.name);
        if (restricted && locals.contains(name)) return missing;
        Id generated=add(token,"generated");
        if (restricted && name.find('.')!=View::npos) {
            protected_rules.insert(generated);
            out.define(generated,"lean:protected");
        }
        out.local_link(generated,current,token.pos,"generated_from");
        pending.push_back({generated,std::move(name),visible});
        return generated;
    }

    // The owner is explicit because a continued structure header is parsed
    // inside the new type scope. Its projection already has an absolute name.
    void parent_projection(Token token,Id owner,bool visible) {
        auto id=out.node(token.pos,token.name,"lean-generated");
        out.local_link(owner,id,token.pos,"contains");
        out.local_link(id,owner,token.pos,"generated_from");
        out.define(id,"lean:receiver");
        parent_fields.insert(id);
        projections.push_back({id,String(token.name),visible});
    }

    // Record declarations in source order, after borrowed spellings expire.
    void publish_names(std::vector<Pending>& names) {
        if (names.empty()) return;
        Id saved=current;
        for (const auto& item:names) {
            current=item.node;
            // The translator's temporary spelling has already expired.
            View stable=expose(item.name,item.visible);
            tails.insert(stable.substr(stable.rfind('.')+1));
        }
        current=saved;
        names.clear();
    }

    // Parents enter scope at the start of a structure body. For a type
    // with no fields, expose them at the next declaration or EOF.
    void publish_pending() {
        publish_names(projections);
        publish_names(pending);
    }

    // A continued field type can start with an application of a parent
    // projection. The projection cannot be redeclared as another field.
    bool parent_field(View name) {
        publish_names(projections);
        if (parent_fields.empty()) return false;
        auto found=locals.find(qualified(name));
        return found!=locals.end() && parent_fields.contains(found->second);
    }

    // Even unnamed syntax bodies must start with fresh lexical binders.
    void start_body() {
        term_depth=0;
        group_depth=View::npos;
        nested.clear();
        header_terms=language==Language::lean;
        proof_body=false;
        witnesses.reset();
        initializing={};
        bound.clear();
        quantified.clear();
        branches.clear();
    }

    // Duplicate names inside one scope never resolve by input order.
    void declare(Token token,View kind,bool visible,bool nonrec=false) {
        // A type parameter remains in scope for every field or constructor.
        auto& parent=scopes.back();
        if (language==Language::lean && !parent.members.empty() && current==parent.owner) {
            parent.variables=std::move(bound);
            for (auto [name,local]:parent.variables) {
                if (!local.type.empty())
                    parent.annotations[name]=annotation(scopes[scopes.size()-2],local.type);
            }
        }
        current=add(token,kind);
        if (language==Language::lean && kind=="field") out.define(current,"lean:receiver");
        tails.insert(token.name.substr(token.name.rfind('.')+1));
        start_body();
        if (nonrec) pending.push_back({current,qualified(token.name),visible});
        else expose(qualified(token.name),visible);
        if (kind=="constructor" && language!=Language::lean && scopes.size()>1)
            expose(scopes[scopes.size()-2].prefix+String(token.name),visible);
    }

    // Preserve dependency evidence even for external packages. Restricted
    // imports need language-specific renaming, so omit those term aliases.
    void include(const Row& row,size_t at,bool opened,bool exported=false) {
        if (row.text(at)=="public" || row.text(at)=="all") ++at;
        if (!identifier(row.text(at))) return;
        auto token=row[at++];
        auto id=add(token,"import");
        out.use(id,token.pos,token.name,"includes:"+domain+String(token.name));
        if (language==Language::lean) {
            out.define(id,modular && !exported?"lean:private-import":"lean:public-import");
            if (imports.empty()) imports.push_back({token.name,{},false});
            return;
        }
        View alias=token.name;
        if (row.text(at)=="as" && identifier(row.text(at+1))) {
            alias=row.text(at+1);
            at+=2;
        }
        if (row.text(at)=="public") ++at;
        if (at<row.size()) return;
        if (imports.size()>=512) throw Invalid{};
        imports.push_back({token.name,alias,opened});
    }

    // Retain every namespace from plain Lean opens. Reject unsupported
    // modifiers as a group rather than applying only part of a restriction.
    void open(const Row& row,size_t at) {
        auto& scope=scopes.back();
        if (!identifier(row.text(at)) || row.text(at)=="scoped") return;
        if (language==Language::lean && row.back().name=="in") return;
        if (language==Language::lean && row.text(at+1)!="(") {
            for (size_t i=at;i<row.size();++i) {
                auto name=row.text(i);
                if (!is_name(name) || name=="in" || name=="hiding" || name=="renaming") return;
            }
            // An intervening open can add a parent to a repeated spelling.
            // Bound the input log separately from the 128 resolved paths.
            // OpenPaths deduplicates only after expanding each command.
            for (;at<row.size();++at) {
                auto name=row.text(at);
                if (scope.opens.size()>=512) throw Invalid{};
                scope.opens.push_back({name,locals_count()});
            }
            return;
        }
        if (!scope.opened.empty() || (at+1<row.size() && row.text(at+1)!="(")) {
            scope.opened="_";
            scope.only.clear();
            return;
        }
        scope.opened=row.text(at);
        scope.selected_at=locals_count();
        for (size_t i=at+2;i<row.size();++i)
            if (identifier(row.text(i))) scope.only.insert(row.text(i));
    }

    // Term and pattern scoping is implemented in proof/terms.hpp.
    void witness_result(const Row& row,size_t at,bool after_colon);
    void filter_witness(const Row& row,size_t at);
    void local_declaration(const Row& row,size_t i,size_t end,bool variables);
    void projected(const Row& row,size_t at);
    void finish_initializer(const Row& row,size_t at);
    void clause(const Row& row);
    size_t pattern(const Row& row,size_t at,size_t end,size_t depth);
    Names& bindings(bool variables,bool parameter);
    size_t bind_names(const Row& row,size_t i,size_t end,Names& names);
    size_t group(const Row& row,size_t i,size_t end,bool variables);
    void close_group();
    size_t binder(const Row& row,size_t i,size_t end,bool variables);
    void terms(const Row& row,size_t at,bool variables=false,size_t end=View::npos,bool parents=false);

    // One anchor supports imports even when the file contains no declarations.
    void finish() {
        auto id=out.anchor("module");
        out.define(id,"includes:"+domain+module);
        for (auto [child,pos]:top) out.local_link(id,child,pos,"contains");
    }
};
}
