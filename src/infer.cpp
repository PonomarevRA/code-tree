#include "grammar_hints.hpp"
#include "infer_groups.hpp"
#include "lisp.hpp"
#include "xml_query/prolog.hpp"

namespace ct::infer {
namespace {
class Scanner final : private GroupRules {
    const File& file;
    const GrammarHints* grammar;
    Output facts;
    std::vector<Function> functions;
    Names names;
    std::vector<bool> labelled;
    struct Binding {
        Id owner;
        Style style;
        bool labelled;
    };
    std::vector<std::vector<Id>> children;
    std::unordered_map<View,std::vector<Binding>> scopes;

    // A sibling scope can use a different calling convention for the same
    // spelling. Resolve the convention and owner together, even on shadowing.
    void enter(Id owner,const Function& fn,bool labelled) {
        auto& active=scopes[at(fn.name)];
        auto style=fn.style;
        if (!active.empty() && active.back().owner==owner && active.back().style!=style)
            style=Style::ambiguous;
        if (!active.empty() && active.back().owner==owner) labelled&=active.back().labelled;
        active.push_back({owner,style,labelled});
    }

    // Namespace every lookup by the original relative file. Guessing another
    // file's imports or package would turn spelling collisions into false calls.
    String key(View name,Id owner) const {
        auto result="infer:"+file.path+":"+String(name);
        if (owner!=missing) result+="#"+std::to_string(owner);
        return result;
    }

    // Fit a grammar-derived declaration to the existing lexical scope and
    // arity model. Only complete bodies with matched boundaries are emitted.
    bool guided(Id i,Function& fn) {
        if (!grammar || !word(i) || !word(i+1) || qualified(i)) return false;
        auto it=grammar->declarations.find(at(i));
        if (it==grammar->declarations.end()) return false;
        auto& shape=it->second;
        Id open=i+2;
        if (shape.parameters && at(open)!="(") return false;
        Id block=shape.parameters?next(open):open;
        if (at(block)!=shape.open) return false;
        Id end=tokens[block].mate;
        if (end==missing) {
            unsigned depth=1;
            for (end=block+1;end<size;end=next(end)) {
                spend();
                if (at(end)==shape.open) ++depth;
                if (at(end)==shape.close && !--depth) break;
            }
        }
        if (end>=size || at(end)!=shape.close) return false;
        fn={i+1,shape.parameters?comma_count(open,true):0,block+1,end,shape.rule};
        if (shape.parameters) {
            fn.params=open;
            fn.optional=optional_count(open,fn.arity);
        }
        return true;
    }

    // Weak declaration shapes need corroboration by another definition with
    // the same introducer. Equations also need a distinct function name.
    void discover() {
        if (grouped(functions)) return;
        Id moduleEnd=0;
        std::unordered_map<View,size_t> repeated;
        Names equations;
        for (Id i=0;i<size;) {
            Function fn{};
            if (guided(i,fn)) {
                functions.push_back(fn);
                i=fn.begin;
            } else if (module(i,fn)) {
                moduleEnd=std::max(moduleEnd,fn.end);
                functions.push_back(fn);
                i=fn.begin;
            } else if (i<moduleEnd && !marker(at(i-1))) {
                ++i;
            } else if (prefix(i,fn) || clause(i,fn) || declaration(i,fn)) {
                if (fn.rule=="repeated") ++repeated[at(fn.name-1)];
                if (fn.rule=="equation" || fn.rule=="guard") equations.insert(at(fn.name));
                functions.push_back(fn);
                i=fn.begin;
            } else ++i;
        }
        // Repeated two-word assignments are also common in configuration.
        // Require a reference to a peer before treating them as equations.
        bool related=false;
        for (auto& fn:functions) {
            if (equations.size()<2 || related) break;
            if (fn.rule!="equation" && fn.rule!="guard") continue;
            for (Id i=fn.begin;i<fn.end;++i) {
                spend();
                if (equations.contains(at(i)) && at(i)!=at(fn.name)) { related=true; break; }
            }
        }
        std::erase_if(functions,[&](const Function& fn){
            if (fn.rule=="repeated") return repeated.at(at(fn.name-1))<2;
            return fn.rule=="equation" && !related;
        });
    }

    // Transfer external argument labels only when a header explicitly
    // separates an external label from the local variable. An ordinary
    // type annotation alone does not imply labels at the call site.
    String labels(Id open,bool declaration) {
        if (open==missing) return {};
        String key;
        bool explicitName=false;
        for (Id i=open+1;i<tokens[open].mate;i=next_item(i,declaration)) {
            spend();
            if (i!=open+1 && at(i-1)!=",") continue;
            if (declaration && word(i) && word(i+1) && at(i+2)==":") explicitName=true;
            else if (!word(i) || at(i+1)!=":") {
                if (declaration) return {};
                key+=":_";
                continue;
            }
            key+=':';
            key+=at(i);
        }
        return declaration && !explicitName ? String{} : key;
    }

    // Distinct enclosing bodies can own declarations with the same spelling.
    // Register each in its own namespace and keep all same-scope overloads.
    void declare() {
        children.resize(functions.size());
        std::vector<Id> parents;
        for (const auto& fn:functions) {
            while (!parents.empty() && functions[parents.back()].end<=fn.name) parents.pop_back();
            auto name=at(fn.name);
            String sig=String(name)+"("+std::to_string(fn.arity)+") ["+String(fn.rule)+"]";
            auto id=facts.node(tokens[fn.name].pos,name,"function",sig);
            // A receiver method owns its body without becoming a free
            // function. Typed dispatch remains in the separate profile.
            if (fn.receiver) {
                labelled.push_back(false);
                parents.push_back(id);
                continue;
            }
            auto owner=parents.empty()?missing:parents.back();
            auto lookup=key(name,owner);
            for (Id d=0;d<=fn.optional;++d) facts.define(id,lookup,fn.arity-d);
            String suffix;
            if (at(fn.name-1)=="func" && fn.rule=="brace" && !fn.optional)
                suffix=labels(arguments(fn.name),true);
            labelled.push_back(!suffix.empty());
            if (!suffix.empty()) facts.define(id,lookup+suffix,fn.arity);
            if (owner!=missing) children[owner].push_back(id);
            else if (fn.style!=Style::postfix) enter(missing,fn,labelled.back());
            parents.push_back(id);
            names.insert(name);
        }
    }

    Id prefix_arity(Id begin,Id end) {
        Id count=0;
        for (Id i=begin;i<end;i=next(i)) {
            spend();
            if (at(i)!=",") ++count;
        }
        return count;
    }

    // Bare calls need simple arguments on the same line. A lone, unapplied
    // function value cannot establish a call in the absence of a type system.
    Id bare_arity(Id i,Id end) {
        Id count=0;
        for (Id j=i+1;j<end && !head(j) && count<=16;j=next(j)) {
            spend();
            bool record=at(j)=="{" && word(j+1) && at(j+2)=="=";
            if (!record && !word(j) && !at(j).empty() && !digit(at(j).front()) && at(j)!="(" && at(j)!="[") break;
            if (at(j)=="then" || at(j)=="else" || at(j)=="in" || at(j)=="end") break;
            ++count;
        }
        return count?count:missing;
    }

    // A statement with at least one comma can pass positional arguments
    // without parentheses. Reject an isolated variable, assignment or field.
    Id statement_arity(Id i,const Function& fn) {
        auto end=fn.end;
        bool insideMethod=at(fn.name-1)=="." && at(fn.name-2)=="self";
        bool afterBinding=insideMethod && (at(i-1)=="=" || at(i-1)=="|");
        if ((!head(i) && !afterBinding) || i+1>=end || head(i+1) || (!word(i+1) && !at(i+1).empty())) return missing;
        Id count=1;
        for (Id j=i+1;j<end && !head(j);j=next(j)) {
            spend();
            if (at(j)=="=" || at(j)==";" || at(j)=="}") break;
            if (at(j)==",") ++count;
        }
        return count>1?count:missing;
    }

    // Each name stays hidden until the enclosing block or function ends.
    // A stack of end positions avoids rescanning signatures at scope exit.
    struct Locals {
        std::vector<Id> closes;
        std::vector<std::pair<Id,View>> values;
        std::unordered_map<View,Id> shadow;

        // Expire nested bindings before considering the next call site.
        void advance(Id i,const Token& token) {
            while (!values.empty() && values.back().first<=i) {
                auto it=shadow.find(values.back().second);
                if (!--it->second) shadow.erase(it);
                values.pop_back();
            }
            while (!closes.empty() && closes.back()<=i) closes.pop_back();
            if (token.text=="{") closes.push_back(token.mate);
        }

        // Bound malformed or overlapping bodies by the containing scope.
        void add(View name,Id end) {
            if (!closes.empty()) end=std::min(end,closes.back());
            if (!values.empty()) end=std::min(end,values.back().first);
            values.emplace_back(end,name);
            ++shadow[name];
        }
    };

    // Skip generic lists, return types, annotations and defaults in ordinary
    // signatures. Retain names inside grouped destructuring patterns.
    void parameters(const Function& fn,Locals& locals) {
        bool ordinary=fn.params!=missing;
        Id begin=ordinary ? fn.params+1 : fn.name+1;
        Id end=ordinary ? tokens[fn.params].mate : fn.begin;
        bool binding=true;
        for (Id i=begin;i<end;) {
            spend();
            Id after=ordinary ? next_item(i,true) : i+1;
            if (ordinary) {
                if (at(i)=="," || at(i)==";") binding=true;
                if (at(i)==":" || at(i)=="=") binding=false;
            }
            if (binding && at(i)!="<") {
                for (Id j=i;j<after;++j) {
                    spend();
                    if (word(j) && names.contains(at(j))) locals.add(at(j),fn.end);
                }
            }
            i=after;
        }
    }

    // A declaration must begin a statement. Assigning to a field or
    // passing a named argument does not introduce a new local variable.
    bool local_value(Id i) const {
        if (!i || !boundary(i-1) || head(i)) return false;
        auto prefix=at(i-1);
        if (prefix!="let" && prefix!="var" && prefix!="val" && prefix!="const" && prefix!="local")
            return false;
        return at(i+1)=="=" || at(i+1)==":=" || at(i+1)==":";
    }

    // A trailing callback block counts as one extra argument. Only
    // parenthesized calls and bare equations use ordinary argument syntax.
    Id call_arity(const Function& fn,Id i,Style target) {
        if (target==Style::postfix) return fn.style==Style::postfix ? 0 : missing;
        if (target==Style::ambiguous) return missing;
        if (fn.style==Style::prefix || fn.style==Style::bracket) {
            auto open=fn.style==Style::prefix?"(":"[";
            if (at(i-1)==open && tokens[i-1].mate<=fn.end)
                return prefix_arity(i+1,tokens[i-1].mate);
            return missing;
        }
        if (target==Style::bare) {
            // A spaced arm or list operator can introduce a bare call.
            bool arm=(at(i-1)=="->" || at(i-1)=="::") &&
                     (head(i) || tokens[i-1].pos.column+2<tokens[i].pos.column);
            // A pipe applies one additional argument to a bare function.
            if (i>=fn.begin+3 && piped(i)) {
                auto explicitCount=bare_arity(i,fn.end);
                return explicitCount==missing ? 1 : explicitCount+1;
            }
            if (!qualified(i) || arm || (fn.rule=="binding" && fn.begin==i))
                return bare_arity(i,fn.end);
            return missing;
        }
        // For "name = (x) -> body" the arrow belongs to the declaration.
        // A receiver's member access later inside the body is still excluded.
        bool first=fn.begin==i && (fn.rule=="indented" || fn.rule=="expression");
        if ((qualified(i) && !first) || at(i-1)=="new") return missing;
        Id open=invocation(i);
        bool pipe=i>=fn.begin+3 && piped(i);
        if (pipe && (open==missing || tokens[open].mate<=fn.end)) return pipe_arity(i,open,fn.end);
        if (open==missing || tokens[open].mate>fn.end) {
            // In an indented body allow a single unparenthesized argument
            // at the start of a branch or an entire return expression.
            if ((fn.rule=="indented" || fn.rule=="indent") &&
                (head(i) || at(i-1)=="then" || at(i-1)=="else") &&
                i+1<fn.end && !head(i+1) && (word(i+1) || (!at(i+1).empty() && digit(at(i+1).front()))) &&
                (i+2==fn.end || at(i+2)=="else" || at(i+2)=="end")) return 1;
            return statement_arity(i,fn);
        }
        auto arity=comma_count(open);
        auto after=next(open);
        if ((at(after)=="do" || at(after)=="{") && at(after+1)=="|") ++arity;
        return arity;
    }

    // Route calls to the innermost matching body, never the signature.
    // The shared Binder handles arity and ambiguity after this local pass.
    void bind() {
        std::vector<Id> owners;
        Id pending=0, deferred=missing;
        Locals locals;

        for (Id i=0;i<size;++i) {
            locals.advance(i,tokens[i]);
            while (!owners.empty() && functions[owners.back()].end<=i) {
                // A postfix word only becomes visible after its terminator.
                const auto& done=functions[owners.back()];
                if (done.style==Style::postfix) enter(missing,done,false);
                for (auto child:children[owners.back()]) scopes.at(at(functions[child].name)).pop_back();
                owners.pop_back();
            }
            if (pending<functions.size() && functions[pending].name==i) {
                parameters(functions[pending],locals);
                for (auto child:children[pending]) enter(pending,functions[child],labelled[child]);
                owners.push_back(pending);
                i=functions[pending++].begin-1;
                continue;
            }
            if (i==deferred && !owners.empty()) {
                locals.add(at(i-1),functions[owners.back()].end);
                deferred=missing;
            }
            if (owners.empty() || !word(i) || !names.contains(at(i))) continue;
            if (functions[owners.back()].rule=="brace" && local_value(i)) {
                const auto& fn=functions[owners.back()];
                if (at(fn.name-1)=="fn" && same_initializer(i)) deferred=i+3;
                else locals.add(at(i),fn.end);
                continue;
            }
            if (locals.shadow.contains(at(i))) continue;
            auto local=scopes.find(at(i));
            if (local==scopes.end() || local->second.empty()) continue;
            auto caller=owners.back();
            auto target=local->second.back();
            auto arity=call_arity(functions[caller],i,target.style);
            if (grammar && i && grammar->calls.contains(at(i-1)) && !qualified(i-1) &&
                (at(i+1)==";" || i+1==functions[caller].end)) arity=0;
            if (arity==missing) continue;
            auto lookup=key(at(i),target.owner);
            if (target.labelled) {
                auto suffix=labels(invocation(i),false);
                if (suffix.empty()) continue;
                lookup+=suffix;
            }
            facts.use(caller,tokens[i].pos,at(i),lookup,arity);
        }
    }
public:
    explicit Scanner(const File& input,const GrammarHints* hints=nullptr)
        :GroupRules(input.text),file(input),grammar(hints),facts(input,"native-inferred") {}
    Facts run() {
        if (markup()) return facts.finish();
        discover();
        if (!functions.empty()) {
            declare();
            bind();
        }
        return facts.finish();
    }
};
}
}

namespace ct {
// Fail closed on malformed delimiters, quotes and work-budget exhaustion.
static Facts infer_program(const File& file,const GrammarHints* hints) {
    if (lisp::candidate(file.text)) return lisp::scan(file,"native-inferred");
    try { return infer::Scanner(file,hints).run(); }
    catch (const SourceFailure& error) {
        return error.rejected();
    } catch (const symbols::Invalid&) {
        Facts failed;
        failed.errors=1;
        return failed;
    }
}

// Keep existing embedded code facts. Only recover a rejected XML document
// after matching all tags, otherwise preserve the original diagnostic.
static Facts inferred(const File& file,const GrammarHints* hints) {
    auto result=infer_program(file,hints);
    if (!result.errors || !file.path.ends_with(".xml") || !symbols::trim(file.text).starts_with("<"))
        return result;
    try {
        if (documents::xmlq::document(file.text)) return {};
    } catch (const symbols::Invalid&) {
        return result;
    }
    return result;
}

Facts scan_inferred(const File& file) { return inferred(file,nullptr); }
Facts guided_scan(const File& file,const GrammarHints& hints) { return inferred(file,&hints); }
}
