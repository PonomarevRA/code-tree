#pragma once
#include "lisp/analyze.hpp"

namespace ct::lisp::detail {
// Non-owning tree navigation. The end of each list is exclusive, including
// lists wrapped by quote abbreviations and comments removed by the reader.
class Forms {
protected:
    const Tree& tree;
    explicit Forms(const Tree& input):tree(input) {}

    bool list(Id i) const { return i<tree.size() && tree[i].kind==Kind::list; }
    View atom(Id i) const { return i<tree.size() && tree[i].kind==Kind::atom ? tree[i].text : View{}; }
    Id next(Id i) const { return i<tree.size() ? tree[i].end : Id(tree.size()); }
    View head(Id i) const { return list(i) && i+1<next(i) ? atom(i+1) : View{}; }

    // A declaration or operator position cannot contain a number, a dot
    // separator, or a keyword argument.
    bool name(Id i) const {
        auto s=atom(i);
        return !s.empty() && s!="." && !s.starts_with("#:") &&
               (s.front()<'0' || s.front()>'9');
    }

    struct Formals {
        Arity range{0,0};
        std::vector<Id> names;
        std::vector<Id> defaults;
    };

    // Rest arguments bind a name without adding a required position.
    // Keep optional defaults as expressions, never treat them as calls
    // to the parameter being introduced.
    bool parameters(Id spec,bool grouped,Formals& out) const {
        if (!list(spec)) {
            if (!name(spec)) return false;
            out.names.push_back(spec);
            out.range.max=missing;
            return true;
        }
        Id end=next(spec);
        bool optional=false;
        for (Id i=grouped ? next(spec+1) : spec+1;i<end;i=next(i)) {
            auto s=atom(i);
            if (s=="." || s=="&" || s=="&rest" || s=="&body") {
                if (i+2!=end || !name(i+1)) return false;
                out.names.push_back(i+1);
                out.range.max=missing;
                return true;
            }
            if (s=="&optional") { optional=true; continue; }
            if (s.starts_with("#:")) {
                if (++i>=end) return false;
                ++out.range.max;
                if (name(i)) ++out.range.min;
            }
            if (s.starts_with("&") && s.size()>1) return false;
            if (list(i)) {
                if (i+2>=next(i) || !name(i+1)) return false;
                out.names.push_back(i+1);
                if (atom(i+2)==":") {
                    if (!optional) ++out.range.min;
                } else {
                    out.defaults.push_back(i+2);
                }
            } else {
                if (!name(i)) return false;
                out.names.push_back(i);
                if (!optional) ++out.range.min;
            }
            ++out.range.max;
        }
        return true;
    }

    // Normalize Scheme function headers, lambda-valued definitions and
    // explicit Lisp/Clojure parameter lists into a single body range.
    struct Definition {
        Id symbol,params,body,end;
        View rule;
        bool grouped=false;
        bool cases=false;
        bool weak=false;
    };
    Definition definition(Id form) const {
        auto op=head(form);
        Id end=next(form),symbol=form+2;
        if (symbol>=end) return {};
        if (op=="defun" || op=="defn" || op=="defn-") {
            Id params=next(symbol);
            if (params<end && tree[params].kind==Kind::string) params=next(params);
            if (!name(symbol) || params>=end || !list(params) || next(params)>=end) return {};
            return {symbol,params,next(params),end,op=="defun"?"(defun name args)":"(defn name args)"};
        }
        if (op!="define" && op!="define/contract" && op!="define/public" && op!="define/private") {
            bool candidate=op.ends_with("define") || op.starts_with("define-") || op.starts_with("def-");
            if (!candidate || op.find("syntax")!=View::npos || op.find("macro")!=View::npos ||
                op=="define-values" || op=="define-record-type" || op=="define-struct" ||
                op=="define-library" || !list(symbol) || next(symbol)>=end ||
                !name(symbol+1) || symbol+1>=next(symbol)) return {};
            return {symbol+1,symbol,next(symbol),end,op,true,false,true};
        }
        Id body=next(symbol);
        if (op=="define/contract") body=next(body);
        if (body>=end) return {};
        if (list(symbol)) {
            if (symbol+1>=next(symbol) || !name(symbol+1)) return {};
            return {symbol+1,symbol,body,end,op=="define/contract"?"(define/contract (name args))":
                    "(define (name args))",true};
        }
        if (!name(symbol) || next(body)!=end) return {};
        auto rhs=head(body);
        Id params=body+2;
        if (params>=end) return {};
        if (rhs=="case-lambda") return {symbol,params,params,end,"(define name (case-lambda))",false,true};
        if ((rhs=="lambda" || rhs=="λ") && next(params)<end)
            return {symbol,params,next(params),end,"(define name (lambda args))"};
        return {};
    }
};
}
