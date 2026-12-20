#include "lisp/forms.hpp"
#include <algorithm>
#include <unordered_map>
#include <unordered_set>

namespace ct::lisp {
namespace {
class Analyzer final : private detail::Forms {
    Analysis result;
    std::map<std::pair<String,String>,size_t> observed;
    std::unordered_map<View,Id> hidden;
    std::vector<View> bindings;
    size_t remaining=32u<<20;

    // Cap amplification when a long caller name is repeated at many sites.
    void charge(size_t bytes) {
        if (bytes>remaining) throw Invalid{};
        remaining-=bytes;
    }

    // Retain rule counts separately from individual declaration coordinates.
    void count(View kind,View pattern) {
        auto& rules=result.evidence.rules;
        auto [slot,inserted]=observed.try_emplace({String(kind),String(pattern)},rules.size());
        if (inserted) {
            charge(192+pattern.size()*2);
            rules.push_back({String(kind),String(pattern)});
        }
        ++rules[slot->second].support;
    }

    // Even untyped values hide globals. A separate stack restores the
    // immediately enclosing binding after a let or lambda exits.
    struct Scope {
        Analyzer& owner;
        size_t mark;
        explicit Scope(Analyzer& self):owner(self),mark(self.bindings.size()) {}
        void bind(View value) {
            if (value.empty()) return;
            owner.bindings.push_back(value);
            ++owner.hidden[value];
        }
        ~Scope() {
            while (owner.bindings.size()>mark) {
                auto it=owner.hidden.find(owner.bindings.back());
                if (!--it->second) owner.hidden.erase(it);
                owner.bindings.pop_back();
            }
        }
    };

    // A locally defined recursive procedure hides an enclosing value.
    // Restore the value before the outer binding stack is unwound.
    struct ProcedureScope {
        Analyzer& owner;
        std::vector<decltype(hidden)::node_type> saved;
        explicit ProcedureScope(Analyzer& self):owner(self) {}
        void expose(View name) {
            auto previous=owner.hidden.extract(name);
            if (previous) saved.push_back(std::move(previous));
        }
        ~ProcedureScope() {
            for (auto& previous:saved) owner.hidden.insert(std::move(previous));
        }
    };

    // The parent key is a source coordinate, so same-named nested
    // definitions in unrelated bodies stay independent.
    Id declare(Id symbol,Id parent,View rule,Arity range,bool weak=false) {
        auto pos=tree[symbol].pos;
        auto& rows=result.evidence.declarations;
        charge(256+atom(symbol).size()+rule.size());
        profile::Declaration row{String(atom(symbol)),{},String(rule),pos.line,pos.column,range.min,weak};
        if (parent!=missing) {
            row.parentLine=rows[parent].line;
            row.parentColumn=rows[parent].column;
            count("nesting",rows[parent].rule+" > "+row.rule);
        }
        count("declaration",rule);
        count("block","s-expression");
        rows.push_back(std::move(row));
        result.arities.push_back(range);
        return Id(rows.size()-1);
    }

    // Only a symbol at the head of a complete list can be a direct call.
    // Keep unresolved names available for the explicit module resolver.
    void call(Id operatorIndex,Id end,Id caller) {
        auto op=atom(operatorIndex);
        if (!name(operatorIndex) || hidden.contains(op) || caller==missing) return;
        Id arity=0;
        for (Id i=operatorIndex+1;i<end;i=next(i)) {
            if (atom(i)==".") return;
            ++arity;
        }
        auto pos=tree[operatorIndex].pos;
        auto& parent=result.evidence.declarations[caller];
        charge(256+parent.name.size()+op.size());
        count("call","(name args)");
        result.evidence.calls.push_back({parent.name,String(op),{},{},"(name args)",
                                         pos.line,pos.column,arity,parent.line,parent.column});
    }

    // Formal and rest parameters shadow ordinary calls. Evaluate optional
    // defaults before introducing later parameters.
    void body(const Formals& formals,Id begin,Id end,Id caller,unsigned depth,bool definitions) {
        Scope local(*this);
        size_t n=0;
        for (Id symbol:formals.names) {
            if (n<formals.defaults.size() && formals.defaults[n]==symbol+1)
                visit(formals.defaults[n++],caller,depth);
            local.bind(atom(symbol));
        }
        sequence(begin,end,caller,depth,definitions);
    }

    // Do not turn gaps in case-lambda arities into callable positions.
    void cases(const Definition& def,Id parent,unsigned depth) {
        std::vector<Arity> alternatives;
        Arity envelope{missing,0};
        for (Id i=def.body;i<def.end;i=next(i)) {
            Formals formals;
            if (!list(i) || i+1>=next(i) || next(i+1)>=next(i) || !parameters(i+1,false,formals)) return;
            envelope.min=std::min(envelope.min,formals.range.min);
            envelope.max=std::max(envelope.max,formals.range.max);
            alternatives.push_back(formals.range);
        }
        if (alternatives.empty()) return;
        Id caller=declare(def.symbol,parent,def.rule,envelope);
        result.cases.emplace(caller,std::move(alternatives));
        for (Id i=def.body;i<def.end;i=next(i)) {
            Formals formals;
            parameters(i+1,false,formals);
            body(formals,next(i+1),next(i),caller,depth,false);
        }
    }

    // Internal definitions share the enclosing procedure's namespace.
    // Weak introducers retain their spelling for group-wide confirmation.
    void define(const Definition& def,Id parent,unsigned depth) {
        if (def.cases) return cases(def,parent,depth);
        Formals formals;
        if (!parameters(def.params,def.grouped,formals)) return;
        String rule=def.weak ? "("+String(def.rule)+" (name args))" : String(def.rule);
        Id caller=declare(def.symbol,parent,rule,formals.range,def.weak);
        body(formals,def.body,def.end,caller,depth,true);
    }

    // Distinguish parallel, sequential, and recursive initializers.
    // Named let binds its procedure only in the body, never in initializers.
    void let(Id begin,Id end,Id caller,unsigned depth,View op) {
        Id named=missing;
        if (op=="let" && begin<end && name(begin)) named=begin++;
        if (begin>=end || !list(begin) || next(begin)>=end) return;
        Scope local(*this);
        bool recursive=op=="letrec" || op=="letrec*";
        bool sequential=op=="let*" || op=="let*-values";
        bool values=op=="let-values" || op=="let*-values" || op=="letrec-values";
        bool flat=tree[begin].text=="[" && begin+1<next(begin) && name(begin+1);
        Id arity=0;
        auto bind=[&](Id symbol) {
            if (values && list(symbol)) {
                for (Id k=symbol+1;k<next(symbol);k=next(k)) local.bind(atom(k));
            } else local.bind(atom(symbol));
        };
        if (recursive || op=="letrec-values")
            for (Id i=begin+1;i<next(begin);i=next(i)) if (list(i) && i+1<next(i)) bind(i+1);
        for (Id i=begin+1;i<next(begin);i=next(i)) {
            if (flat) {
                if (!name(i) || i+1>=next(begin)) return;
                visit(i+1,caller,depth);
                bind(i);
                ++i;
            } else {
                if (!list(i) || i+1>=next(i)) return;
                sequence(next(i+1),next(i),caller,depth,false);
                if (sequential) bind(i+1);
            }
            ++arity;
        }
        if (!flat && !sequential && !recursive && op!="letrec-values")
            for (Id i=begin+1;i<next(begin);i=next(i)) bind(i+1);
        if (named!=missing) {
            caller=declare(named,caller,"(let name args)",{arity,arity});
            // A parameter of this same let takes precedence over its name.
            auto start=bindings.begin()+local.mark;
            if (std::find(start,bindings.end(),atom(named))==bindings.end()) {
                ProcedureScope procedure(*this);
                procedure.expose(atom(named));
                return sequence(next(begin),end,caller,depth,true);
            }
        }
        bool declarations=named!=missing || (caller==missing && !arity);
        sequence(next(begin),end,caller,depth,declarations);
    }

    // Scheme do evaluates initial values outside the loop. Its termination
    // clause is a sequence of expressions, not an application of the test.
    void iteration(Id spec,Id end,Id caller,unsigned depth) {
        if (spec>=end || !list(spec) || next(spec)>=end || !list(next(spec))) return;
        Scope local(*this);
        for (Id i=spec+1;i<next(spec);i=next(i)) {
            if (!list(i) || i+2>=next(i) || !name(i+1)) return;
            visit(i+2,caller,depth);
        }
        for (Id i=spec+1;i<next(spec);i=next(i)) local.bind(atom(i+1));
        for (Id i=spec+1;i<next(spec);i=next(i))
            sequence(next(i+2),next(i),caller,depth,false);
        Id test=next(spec);
        sequence(test+1,next(test),caller,depth,false);
        sequence(next(test),end,caller,depth,false);
    }

    // Nested quasiquotation needs the same number of escapes before an
    // embedded expression can produce calls. Syntax objects stay opaque.
    void quasi(Id i,Id caller,unsigned depth,unsigned levels) {
        if (depth>192) throw Invalid{};
        auto kind=tree[i].kind;
        auto op=head(i);
        if (kind==Kind::syntax || kind==Kind::quote || op=="quote" || op=="syntax") return;
        if (kind==Kind::unquote || op=="unquote" || op=="unquote-splicing") --levels;
        if (kind==Kind::quasiquote || op=="quasiquote") ++levels;
        for (Id j=i+1;j<next(i);j=next(j)) {
            if (levels) quasi(j,caller,depth+1,levels);
            else visit(j,caller,depth+1);
        }
    }

    // A clause's first datum is a pattern in case/match. In cond it is
    // a test expression. The containing clause itself is never a call.
    void clauses(Id i,Id end,Id caller,unsigned depth,bool patterns) {
        if (patterns && i<end) {
            visit(i,caller,depth);
            i=next(i);
        }
        for (;i<end;i=next(i)) {
            if (!list(i) || i+1>=next(i)) continue;
            sequence(patterns ? next(i+1) : i+1,next(i),caller,depth,false);
        }
    }

    // Skip quoted data and macro templates before ordinary call traversal.
    // Depth is measured in nested syntax, not the number of siblings.
    void visit(Id i,Id caller,unsigned depth) {
        if (depth>192) throw Invalid{};
        if (tree[i].kind==Kind::quasiquote) return quasi(i+1,caller,depth+1,1);
        if (!list(i) || next(i)==i+1) return;
        auto op=head(i);
        Id args=next(i+1),end=next(i);
        static const std::unordered_set<View> opaque{
            "quote","syntax","quote-syntax","quasisyntax","syntax-case","syntax-rules",
            "define-syntax","define-syntaxes","define-syntax-rule","define-for-syntax",
            "defmacro","define-macro","begin-for-syntax","require","provide","import","export",
            "library","define-library","module","module+","module*","include","declare","ns",
            "define-record-type","define-struct","struct","function","syntax-parse"};
        // Clojure evaluates vector and map elements independently. A symbol
        // at position zero is a value, even when a procedure shares its name.
        if (caller!=missing && result.evidence.declarations[caller].rule=="(defn name args)") {
            if (tree[i].text!="(") return sequence(i+1,end,caller,depth+1,false);
            if (op=="do") return sequence(args,end,caller,depth+1,false);
            if (op=="loop") return let(args,end,caller,depth+1,"let*");
        }
        if (opaque.contains(op)) return;
        if (op=="quasiquote") {
            if (args<end) quasi(args,caller,depth+1,1);
            return;
        }
        if (op=="let" || op=="let*" || op=="letrec" || op=="letrec*" ||
            op=="let-values" || op=="let*-values" || op=="letrec-values")
            return let(args,end,caller,depth+1,op);
        if (op=="do") return iteration(args,end,caller,depth+1);
        // The simple Racket iteration clauses bind like let or let*. Skip
        // accumulator forms whose second list is itself another binding list.
        if (op.starts_with("for/fold") || op.starts_with("for*/fold")) return;
        if (op=="for" || op.starts_with("for/")) return let(args,end,caller,depth+1,"let");
        if (op=="for*" || op.starts_with("for*/")) return let(args,end,caller,depth+1,"let*");
        if (op=="lambda" || op=="λ" || op=="fn") {
            Formals formals;
            if (args<end && parameters(args,false,formals))
                body(formals,next(args),end,caller,depth+1,false);
            return;
        }
        if (op=="cond" || op=="case" || op=="match")
            return clauses(args,end,caller,depth+1,op!="cond");
        if (op=="define" || op=="define/contract" || op=="defun" || op=="defn" || op=="case-lambda") return;
        if (caller==missing) return;
        static const std::unordered_set<View> special{
            "if","and","or","begin","begin0","when","unless","set!","progn","delay","else"};
        if (!special.contains(op)) call(i+1,end,caller);
        sequence(i+1,end,caller,depth+1,false);
    }

    // Body-level values shadow imported procedures, including forward uses.
    // A top-level begin or library is a transparent declaration container.
    void sequence(Id first,Id end,Id caller,unsigned depth,bool definitions) {
        if (depth>192) throw Invalid{};
        ProcedureScope procedures(*this);
        if (definitions && !hidden.empty()) {
            for (Id i=first;i<end;i=next(i)) {
                auto def=definition(i);
                if (!def.rule.empty() && !def.weak) procedures.expose(atom(def.symbol));
            }
        }
        Scope scope(*this);
        for (Id i=first;i<end;i=next(i)) {
            if (head(i)=="define" && i+2<next(i) && name(i+2) && definition(i).rule.empty())
                scope.bind(atom(i+2));
        }
        for (Id i=first;i<end;i=next(i)) {
            auto op=head(i);
            if (definitions && !op.empty()) {
                auto def=definition(i);
                if (!def.rule.empty()) { define(def,caller,depth+1); continue; }
                if (op=="begin") {
                    sequence(i+2,next(i),caller,depth+1,true);
                    continue;
                }
                if (caller==missing && (op=="library" || op=="define-library") && i+2<next(i)) {
                    sequence(next(i+2),next(i),caller,depth+1,true);
                    continue;
                }
            }
            if (op=="define" && i+2<next(i) && name(i+2) && caller!=missing)
                sequence(i+3,next(i),caller,depth+1,false);
            else visit(i,caller,depth);
        }
    }

public:
    explicit Analyzer(const Tree& input):Forms(input) {}
    // Root declarations have no synthetic caller or parent.
    Analysis run() {
        sequence(0,Id(tree.size()),missing,0,true);
        return std::move(result);
    }
};
}

Analysis analyze(const Tree& tree) { return Analyzer(tree).run(); }
}
