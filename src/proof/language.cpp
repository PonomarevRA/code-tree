#include "proof/terms.hpp"
#include "proof/additive.hpp"
#include "proof/tactics.hpp"
#include "proof/parents.hpp"
#include "proof/extensional.hpp"
#include "proof/returns.hpp"
#include <array>

namespace ct::documents::proof {
namespace {

// A keyword identifies the declaration even when type parameters intervene
// between its name and the first colon.
View lean_kind(View head) {
    if (head=="def" || head=="abbrev" || head=="opaque" || head=="irreducible_def")
        return "definition";
    if (head=="theorem" || head=="lemma") return "theorem";
    if (head=="axiom" || head=="constant") return "axiom";
    if (head=="structure" || head=="inductive" || head=="class" || head=="instance") return head;
    return {};
}

class Scanner final : public Binding {
    static constexpr size_t scope_limit=64;
    std::array<View,scope_limit> headers{};
    Additive additive;
    TacticSyntax tactics;
    Parents parents;
    Extensional extensional;
    Row last_head;

    // Parent extraction can span multiple physical lines.
    auto projection() {
        return [this](Token field,Id owner,bool visible) { parent_projection(field,owner,visible); };
    }

    // Keep one borrowed token until the next nonempty row distinguishes
    // "extends label" followed by ": Parent" from an ordinary parent.
    void parent_terms(const Row& row,size_t at,size_t end) {
        if (end==row.size() && end>at && parents.pending_label())
            last_head.push_back(row[--end]);
        terms(row,at,false,end,true);
    }

    void flush_head(View next) {
        if (last_head.empty()) return;
        if (next!=":") terms(last_head,0);
        last_head.clear();
    }
    bool nonrec=false,instance_prefix=false;
    bool header=false,pending_visibility=false,next_visible=false;
    bool variable_continuation=false,constructor_pending=false;
    View pending_kind;
    bool pending_abbrev=false;
    size_t attribute_depth=0;
    Id declaration_indent=0;
    std::vector<Scope::Open> next_opens;
    size_t restore_opens=View::npos,open_depth=0;
    Id open_indent=0;
    Id macro_owner=missing;

    // Lean closes namespace/section blocks with end. Type members, Agda
    // nested modules and Idris namespaces use a strictly deeper indentation.
    void enter(Id owner,View name,Id indent,bool visible,View members={}) {
        String prefix=scopes.back().prefix;
        if (!name.empty() && name!="_") prefix.append(name).push_back('.');
        if (prefix.size()>1024 || scopes.size()>=scope_limit) throw Invalid{};
        push({std::move(prefix),owner,indent,visible,members,{},{},{}});
        current=missing;
    }

    // Each component opens a scope. Section labels only match end commands.
    // After a partial end, the dotted node no longer owns new declarations.
    void lean_scope(View path,Id owner,bool namespaced,bool visible) {
        size_t start=0;
        auto push_component=[&](View prefix) {
            auto label=prefix.substr(start);
            Id parent=prefix.size()==path.size() ? owner : scopes.back().owner;
            enter(parent,namespaced ? label : View{},0,visible);
            headers[scopes.size()-1]=label;
            start=prefix.size()+1;
        };
        proofs::namespace_prefixes(path,push_component);
        push_component(path);
    }

    // A single end A.B can close a namespace and a named section, even
    // when they began on different lines. Check all labels before popping.
    void lean_end(View path) {
        size_t keep=scopes.size();
        for (;;) {
            if (keep==1) return;
            auto label=headers[--keep];
            if (path==label) break;
            if (label.empty() || !path.ends_with(label)) return;
            path.remove_suffix(label.size());
            if (!path.ends_with('.')) return;
            path.remove_suffix(1);
        }
        while (scopes.size()>keep) leave();
    }

    // Remove declaration modifiers, including balanced Lean attributes.
    size_t modifiers(const Row& row,bool& visible) {
        size_t at=0;
        while (at<row.size()) {
            auto name=row.text(at);
            if (attribute_depth || (name=="@" && row.text(at+1)=="[")) {
                if (!attribute_depth) { at+=2; attribute_depth=1; }
                while (at<row.size() && attribute_depth) {
                    if (row.text(at)=="[") ++attribute_depth;
                    if (row.text(at)=="]") --attribute_depth;
                    ++at;
                }
                continue;
            }
            // Local and scoped control instance registration. The named
            // declaration still follows the surrounding visibility rules.
            if (language==Language::lean && (name=="local" || name=="scoped")) {
                if (row.text(at+1)=="instance") return at+1;
                if (at+1==row.size()) {
                    instance_prefix=true;
                    return row.size();
                }
            }
            if (name=="public" || (name=="export" && language==Language::idris)) visible=true;
            else if (name=="private") visible=false;
            else if (language==Language::lean && name=="nonrec") nonrec=true;
            else if (name!="protected" && name!="noncomputable" && name!="unsafe" &&
                     name!="partial" && name!="meta" && name!="total" && name!="covering") break;
            ++at;
        }
        return at;
    }

    // "open A B in" scopes simple opens to one following declaration.
    // Keep the original scope intact across comments and stacked attributes.
    void command_opens(const Row& row,size_t at) {
        auto head=row.text(at);
        // Capture the environment only after the previous declaration's
        // delayed names have become visible.
        if (head=="open") publish_pending();
        bool scoped=head=="open" && row.back().name=="in";
        bool declaration=!lean_kind(head).empty();
        auto& paths=scopes.back().opens;
        bool boundary=declaration || head=="open" || head=="end" || head=="namespace" ||
                      head=="section" || row.front().pos.column<=open_indent;
        if (restore_opens!=View::npos && pending_kind.empty() && boundary) {
            if (open_depth==scopes.size()) paths.resize(restore_opens);
            restore_opens=View::npos;
        }
        if (scoped) {
            for (size_t i=at+1;i+1<row.size();++i) {
                auto name=row.text(i);
                if (!is_name(name) || name=="scoped" || name=="hiding" ||
                    name=="renaming" || name=="in") return;
            }
            for (size_t i=at+1;i+1<row.size();++i) {
                if (next_opens.size()>=64) throw Invalid{};
                next_opens.push_back({row.text(i),locals_count()});
            }
        } else if (!next_opens.empty()) {
            if (declaration) {
                restore_opens=paths.size();
                open_depth=scopes.size();
                open_indent=row.front().pos.column;
                paths.insert(paths.end(),next_opens.begin(),next_opens.end());
            }
            next_opens.clear();
        }
    }

    // Fixed local notation owns its right-hand side. A local tactic
    // macro owns explicit references inside its syntax quotation only.
    bool local_syntax(const Row& row) {
        if (row.local_keyword.name.empty()) return false;
        auto kind=row.text(1);
        bool notation=kind=="notation" && row.text(2)=="=>";
        bool macro=kind=="macro" && row.size()>=5 && row.back().name=="=>" &&
                   row.text(row.size()-2)=="tactic" && row.text(row.size()-3)==":";
        if (!notation && !macro) return false;
        publish_pending();
        start_body();
        current=add(row.local_keyword,kind);
        if (macro) macro_owner=current;
        else terms(row,3);
        current=missing;
        return true;
    }

    // Imports, namespace declarations and lexical open commands have no
    // body and must not attach references to the preceding proof.
    bool command(const Row& row,size_t at,bool visible) {
        auto head=row.text(at),name=row.text(at+1);
        Id indent=row.front().pos.column;
        bool lean=language==Language::lean;
        if (head=="import" || (head=="open" && name=="import")) {
            include(row,at+1+(head=="open"),language==Language::idris || head=="open",visible);
        } else if (head=="open") open(row,at+1);
        else if (lean && head=="variable") {
            variable_continuation=true;
            terms(row,at+1,true);
        } else if (lean && head=="end") {
            lean_end(is_name(name) ? name : View{});
        } else if (lean && (head=="section" || head=="mutual")) {
            auto label=head=="section" && is_name(name) ? name : View{};
            lean_scope(label,scopes.back().owner,false,visible);
        } else if (!lean && (head=="mutual" || head=="postulate" || head=="field" || head=="abstract")) {
            View members=head=="postulate"?"axiom":scopes.back().members;
            enter(scopes.back().owner,{},indent,visible,members);
            if (!members.empty() && at+1<row.size()) {
                this->members(row,at+1);
                return true;
            }
        } else if (head=="module" && !header && scopes.size()==1) {
            header=true;
            if (lean) { modular=true; scopes.back().visible=false; }
            else if (identifier(name)) module=name;
        } else if ((head=="namespace" || (head=="module" && !lean)) && identifier(name)) {
            auto id=add(row[at+1],"namespace");
            if (lean) lean_scope(name,id,true,visible);
            else enter(id,name,indent,visible);
        } else return false;
        if (lean) {
            publish_pending();
            nonrec=false;
        }
        current=missing;
        return true;
    }

    // Several names can share one annotation in Agda or Idris. Keep each
    // symbol and its own reference sites in the common type expression.
    bool signature(const Row& row,size_t at,View kind,bool visible) {
        if (!is_name(row.text(at))) return false;
        size_t end=at+1;
        if (language==Language::agda) {
            while (end<row.size() && is_name(row.text(end))) ++end;
        } else if (language==Language::idris) {
            while (row.text(end)=="," && is_name(row.text(end+1))) end+=2;
        }
        if (row.text(end)!=":") return false;
        if (end-at>128) throw Invalid{};
        for (size_t i=at;i<end;++i) {
            if (row.text(i)==",") continue;
            declare(row[i],kind,visible);
            terms(row,end);
        }
        return true;
    }

    // Group fields and constructors under their parent type. Constructors
    // may share one line when separated by vertical bars or follow a line break.
    void members(const Row& row,size_t at) {
        View kind=scopes.back().members;
        if (language==Language::lean && kind=="field" && parent_field(row.text(at))) {
            terms(row,at);
            return;
        }
        if (kind=="constructor" && (constructor_pending || row.text(at)=="|" || row.text(at)=="=")) {
            constructor_pending=false;
            while (at<row.size()) {
                if (row.text(at)=="|" || row.text(at)=="=") ++at;
                if (at==row.size()) { constructor_pending=true; return; }
                if (!is_name(row.text(at))) return;
                declare(row[at++],kind,scopes.back().visible);
                size_t start=at;
                while (at<row.size() && row.text(at)!="|") ++at;
                terms(row,start,false,at);
            }
        } else if (row.text(at)=="constructor" && identifier(row.text(at+1))) {
            declare(row[at+1],"constructor",scopes.back().visible);
        } else if (language==Language::lean && kind=="field" && is_name(row.text(at)) &&
                   (row.text(at+1)=="(" || row.text(at+1)=="{" || row.text(at+1)=="[" ||
                    row.text(at+1)=="⦃")) {
            declare(row[at],kind,scopes.back().visible);
            terms(row,at+1);
        } else if (!signature(row,at,kind,scopes.back().visible)) terms(row,at);
    }

    // Commands without a term owner cannot contribute uses to the preceding
    // declaration, even when they mention one of its local dependencies.
    static bool standalone(View name) {
        static const std::unordered_set<View> commands{
            "example","#","attribute","export","include","omit","set_option","universe",
            "universes","syntax","macro","macro_rules","elab","elab_rules","notation",
            "infix","infixl","infixr","postfix","prefix","deriving","initialize",
            "scoped","local","builtin_initialize"
        };
        return commands.contains(name);
    }

    // Batteries aliases refer to an existing constant, even when an alias
    // reuses its short name. Only accept a complete command on this row.
    void lean_alias(const Row& row,size_t at,bool visible) {
        publish_pending();
        current=missing;
        nonrec=false;
        size_t first=at+1,last=first,target=at+3;
        if (row.text(first)=="⟨") {
            first=at+2;
            last=at+4;
            target=at+7;
            if (row.text(at+3)!="," || row.text(at+5)!="⟩") return;
        }
        if (target+1!=row.size() || row.text(target-1)!=":=" || !is_name(row.text(target))) return;
        for (size_t i=first;i<=last;i+=2)
            if (!is_name(row.text(i)) && row.text(i)!="_") return;
        // Both directions of an iff alias resolve against the same environment.
        for (size_t i=first;i<=last;i+=2) {
            if (row.text(i)=="_") continue;
            declare(row[i],"alias",visible,true);
            terms(row,target);
        }
        publish_pending();
        current=missing;
    }

    // Only named instances have a source identifier. Anonymous examples
    // and commands produce no synthetic declarations.
    void lean(const Row& row,size_t at,bool visible) {
        if (pending_kind.empty() && row.text(at)=="alias") {
            lean_alias(row,at,visible);
            return;
        }
        auto kind=pending_kind.empty() ? lean_kind(row.text(at)) : pending_kind;
        if (kind.empty()) {
            nonrec=false;
            if (standalone(row.text(at))) {
                publish_pending();
                current=missing;
                if (row.text(at)=="attribute" && scopes.back().prefix.empty()) {
                    extensional.command(row,at,module,[&](Token attr,Token extra) {
                        if (current==missing) current=add(attr,"attribute");
                        publish_generated(extra,visible,true);
                    });
                    publish_pending();
                    current=missing;
                }
            } else terms(row,at);
            return;
        }
        publish_pending();
        bool abbrev=pending_kind.empty() ? row.text(at)=="abbrev" : pending_abbrev;
        if (pending_kind.empty()) ++at;
        pending_kind={};
        if (kind=="class" && row.text(at)=="inductive") { ++at; kind="inductive"; }
        if (kind=="instance" && row.text(at)=="(" && row.text(at+1)=="priority") {
            while (at<row.size() && row.text(at)!=")") ++at;
            if (at<row.size()) ++at;
        }
        if (at==row.size()) {
            pending_kind=kind;
            pending_abbrev=abbrev;
            pending_visibility=true;
            next_visible=visible;
            current=missing;
            return;
        }
        if (!is_name(row.text(at))) {
            nonrec=false;
            current=missing;
            return;
        }
        auto token=row[at++];
        declare(token,kind,visible,nonrec);
        nonrec=false;
        Signature::Conclusion translated;
        if (kind=="class" || kind=="structure" || kind=="inductive") {
            out.define(current,"lean:nominal:"+qualified(token.name));
        } else if (kind=="definition" || kind=="theorem") {
            translated=Signature(row,at).record(out,current,qualified(token.name),scopes.back().prefix,[this](View name) {
                for (const auto& scope:scopes)
                    if (scope.variables.contains(name)) return true;
                return false;
            });
        }
        if (abbrev) parents.alias(qualified(token.name));
        extensional.generated(token,kind,[&](Token extra) { publish_generated(extra,visible,true); });
        if (auto extra=additive.generated(token,scopes.back().prefix)) {
            Id generated=publish_generated(*extra,visible);
            translated.publish(out,generated);
        }
        if (kind!="structure" && kind!="class" && kind!="inductive") {
            terms(row,at);
            return;
        }
        if (kind!="inductive") {
            auto name=qualified(token.name);
            parents.begin(row,at,Token{name,token.pos},current,visible,projection());
        }
        size_t body=at;
        while (body<row.size() && row.text(body)!="where" && row.text(body)!="|") ++body;
        if (kind=="inductive") terms(row,at,false,body);
        else parent_terms(row,at,body);
        View member=kind=="inductive"?"constructor":"field";
        enter(current,token.name,row.front().pos.column,visible,member);
        current=scopes.back().owner;
        if (row.text(body)=="where") ++body;
        if (body<row.size()) members(row,body);
    }

    // Agda and Idris attach one or more equations to a signature. Only
    // aligned declarations qualify, excluding indented local annotations.
    void layout(const Row& row,size_t at,bool visible) {
        View head=row.text(at);
        if (head=="data" || head=="record" || head=="interface") {
            size_t name=at+1;
            if (head=="interface") {
                for (size_t i=name;i<row.size();++i)
                    if (row.text(i)=="=>") name=i+1;
            }
            if (!is_name(row.text(name))) { current=missing; return; }
            auto token=row[name];
            declare(token,head,visible);
            if (name>at+1) terms(row,at+1,false,name-1);
            size_t body=name+1;
            while (body<row.size() && row.text(body)!="=") ++body;
            terms(row,name+1,false,body);
            if (row.back().name=="where" || (language==Language::idris && head=="data")) {
                enter(current,token.name,row.front().pos.column,visible,head=="data"?"constructor":"field");
                if (body<row.size()) members(row,body);
            }
        } else if (!signature(row,at,"definition",visible)) clause(row);
    }

public:
    Scanner(Output& out,Language lang,View path):Binding(out,lang,path) {}

    // Quoted commands are never declarations. Only inspect literal
    // tactic operands, skipping antiquotations and syntax parameters.
    void macro_terms(const Row& row) {
        if (macro_owner==missing || row.empty()) return;
        current=macro_owner;
        for (size_t i=1;i<row.size();++i) {
            auto prev=row.text(i-1);
            if (prev=="exact" || prev=="apply" || prev=="unfold" || prev=="refine" ||
                prev=="[" || prev==",") terms(row,i,false,i+1);
        }
        current=missing;
    }

    // A standalone export modifier applies to exactly the next Idris
    // declaration. A private Agda block lasts until its indentation ends.
    void consume(const Row& row) {
        macro_owner=missing;
        flush_head(row.text(0));
        if (language==Language::lean && parents.continuation(row,projection())) {
            parent_terms(row,0,parents.body());
            if (parents.body()+1<row.size()) members(row,parents.body()+1);
            return;
        }
        auto indent=row.front().pos.column;
        while (scopes.size()>1 && scopes.back().indent>=indent) {
            if (scopes.back().indent==indent && row.text(0)=="|" &&
                scopes.back().members=="constructor") break;
            leave();
            current=missing;
            constructor_pending=false;
        }
        // After a line break, local/scoped may introduce notation instead.
        // Keep the declaration modifiers only for the next instance keyword.
        if (instance_prefix && row.text(0)!="instance") {
            pending_visibility=false;
            nonrec=false;
        }
        instance_prefix=false;
        bool visible=pending_visibility ? next_visible : scopes.back().visible;
        if (language==Language::lean) {
            additive.observe(row);
            extensional.observe(row);
        }
        auto at=modifiers(row,visible);
        pending_visibility=false;
        if (at==row.size()) {
            if (language!=Language::agda) {
                pending_visibility=true;
                next_visible=visible;
            }
            if (language==Language::agda && row.text(0)=="private")
                enter(scopes.back().owner,{},indent,false);
            return;
        }
        if (variable_continuation && (row.text(at)=="(" || row.text(at)=="{" ||
                                      row.text(at)=="[" || row.text(at)=="⦃")) {
            terms(row,at,true);
            return;
        }
        variable_continuation=false;
        if (language==Language::lean && scopes.back().members.empty()) {
            command_opens(row,at);
            if (local_syntax(row)) return;
            tactics.observe(row,at,visible,[this](Token rule,bool exported) {
                publish_tactic(rule,exported);
            });
        }
        if (command(row,at,visible)) return;
        if (!scopes.back().members.empty()) { members(row,at); return; }
        if (language==Language::lean) { lean(row,at,visible); return; }
        if (current!=missing && indent>declaration_indent) { terms(row,at); return; }
        declaration_indent=indent;
        layout(row,at,visible);
    }

    // A file may finish immediately after the body of a nonrec declaration.
    void finish() {
        flush_head({});
        parents.finish(projection());
        publish_pending();
        Binding::finish();
    }
};
}
}

namespace ct::documents {
// Streaming extraction of declarations and lexical references only.
// No elaboration, tactic evaluation or loading of dependencies.
void proof_language(const File& file,Output& out) {
    using namespace proof;
    Language lang=Language::lean;
    if (file.path.ends_with(".agda")) lang=Language::agda;
    if (file.path.ends_with(".idr")) lang=Language::idris;
    Lines lines(file.text);
    Lexer lexer(lang);
    Scanner scanner(out,lang,file.path);
    Row row;
    while (!lines.rest.empty()) {
        lexer.scan(lines.next(),lines,row);
        if (!row.empty()) scanner.consume(row);
        if (!lexer.tactic_terms().empty()) scanner.macro_terms(lexer.tactic_terms());
    }
    lexer.finish();
    scanner.finish();
}
}
