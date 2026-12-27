#pragma once
#include "proof/tokens.hpp"

namespace ct::documents::proof {

// Only use written signatures. A value's type and a method's explicit
// argument must independently identify the same structure.
class Signature {
    const Row& row;
    size_t start;

    // Skip a whole binder or argument. A split group supplies no evidence.
    size_t group(size_t i) const {
        size_t depth=0;
        for (;i<row.size();++i) {
            View v=row.text(i);
            if (v=="(" || v=="{" || v=="[" || v=="⦃") ++depth;
            if (v==")" || v=="}" || v=="]" || v=="⦄") {
                if (!depth) return row.size();
                if (!--depth) return i;
            }
        }
        return row.size();
    }

public:
    // Read only a complete, written binder type. A partial annotation such
    // as "(x : T" may still continue with an arrow or equality on the next row.
    View binder_type(size_t open,size_t colon,size_t end) const {
        size_t stop=group(open);
        return stop<end ? annotation(colon+1,stop) : View{};
    }

    // Reject an infix conclusion such as T x = T y or T x → T y. A
    // lambda argument consumes the rest of a type application.
    View application(size_t begin,size_t end,bool qualified=false) const {
        View name=row.text(begin);
        View tail=name.substr(name.rfind('.')+1);
        if (begin>=end || tail.empty() || tail.front()<'A' || tail.front()>'Z' ||
            (!qualified && tail!=name) || !lean_identifier(name) ||
            tail=="Type" || tail=="Prop" || tail=="Sort") return {};
        for (size_t i=begin+1;i<end;++i) {
            View v=row.text(i);
            if (v=="fun" || v=="λ") return name;
            if (v=="(") {
                i=group(i);
                if (i>=end) return {};
            } else if (!lean_identifier(v) && v!="_") return {};
        }
        return name;
    }

    // Count positional arguments of a bounded, parenthesized application.
    // Named arguments are rejected before this pass. Nested terms occupy
    // one position regardless of the number of identifiers inside them.
    Id positional_arguments(size_t end) const {
        Id arguments=0;
        for (size_t i=start+1;i<end;++i) {
            View v=row.text(i);
            if (v=="(") {
                i=group(i);
                if (i>=end) return missing;
            } else if (!lean_identifier(v) && v!="_" && v.find_first_not_of("0123456789")!=View::npos) {
                return missing;
            }
            ++arguments;
        }
        return arguments;
    }

    // A written local type may be an application or a proposition.
    // The notation ↔ names the root type even inside another namespace.
    View annotation(size_t begin,size_t end) const {
        View type=application(begin,end,true);
        if (!type.empty()) return type;
        auto head=connective(begin,end);
        if (head=="Iff") return "_root_.Iff";
        if (head=="And") return "_root_.And";
        return {};
    }

private:
    // Only strip parentheses enclosing the whole proposition. An arrow or
    // a quantifier on the left can bind the entire equivalence. A comma may
    // belong to a leading sum or product, as in ∏ x ∈ s, f x = 0 ↔ ….
    View connective(size_t begin,size_t end) const {
        for (unsigned depth=0;depth<8 && row.text(begin)=="(" && group(begin)+1==end;++depth) {
            ++begin;
            --end;
        }
        View head;
        bool disjunction=false;
        bool big_operator=false;
        for (size_t i=begin;i<end;++i) {
            View v=row.text(i);
            if (v=="(" || v=="[" || v=="{" || v=="⦃") {
                i=group(i);
                if (i>=end) return {};
            } else if (v=="∏" || v=="∑") {
                big_operator=true;
            } else if (v=="," && big_operator) {
                big_operator=false;
            } else if (v=="↔" || v=="<->") {
                if (head=="Iff" || i==begin || i+1==end || big_operator) return {};
                head="Iff";
            } else if (v=="∧" && head.empty() && i>begin && i+1<end) {
                head="And";
            } else if (v=="∨") {
                disjunction=true;
            } else if (v=="→" || v=="->" || v=="∀" || v=="∃" || v=="forall" ||
                       v=="λ" || v=="fun" || v=="let" || v=="if" || v=="match" ||
                       v=="by" || v=="show" || v=="=>" || v=="," || v=="$" || v==";" ||
                       v=="↦" || v=="⇒") return {};

            // An unparenthesized quantifier consumes its entire right-hand
            // body. Only the connectives to its left determine the head.
            if (v=="↔" || v=="<->" || v=="∧" || v=="∨") {
                auto next=row.text(i+1);
                if (next!="∃" && next!="∀" && next!="forall") continue;
                if (big_operator || (head=="And" && disjunction)) return {};
                for (size_t j=i+3;j+1<end;++j)
                    if (row.text(j)==",") return head;
                return {};
            }
        }
        if (big_operator || (head=="And" && disjunction)) return {};
        return head;
    }

    // A relative annotation can denote the owner only through a lexical
    // ancestor of the declaration. A matching last component is insufficient.
    static bool names_owner(View owner,View prefix,View type) {
        if (type.empty()) return false;
        if (type.starts_with("_root_.")) return owner==type.substr(7);
        for (;;) {
            if (owner.starts_with(prefix) && owner.substr(prefix.size())==type) return true;
            if (prefix.empty()) return false;
            prefix.remove_suffix(1);
            prefix=prefix.substr(0,prefix.rfind('.')+1);
        }
    }

    // A parameter named T is not the global structure T.
    bool shadowed(View name,size_t end) const {
        for (size_t i=start;i<end;++i) {
            View v=row.text(i);
            if (v=="(" || v=="{" || v=="[" || v=="⦃") {
                size_t stop=group(i);
                for (++i;i<stop && row.text(i)!=":";++i)
                    if (row.text(i)==name) return true;
                i=stop;
            }
        }
        return false;
    }

    // Find the type separator and count simple binder names. A default
    // argument or an incomplete binder prevents an exact application check.
    size_t parameter(size_t open,size_t stop,Id& arguments) const {
        size_t colon=open+1;
        while (colon<stop && row.text(colon)!=":") {
            if (!lean_identifier(row.text(colon)) && row.text(colon)!="_") arguments=missing;
            ++colon;
        }
        if (colon==open+1 || colon==stop) arguments=missing;
        for (size_t j=colon+1;j<stop;++j)
            if (row.text(j)==":=") arguments=missing;
        if (arguments!=missing) arguments+=Id(colon-open-1);
        return colon;
    }

public:
    Signature(const Row& line,size_t first):row(line),start(first) {}

    // Translating an algebraic theorem preserves its logical connective.
    // Other result types may themselves change under to_additive.
    struct Conclusion {
        View type;
        Id arguments=0;

        // The index compares this arity with the arguments at each use.
        void publish(Output& out,Id node) const {
            if (!type.empty()) out.define(node,"lean:result:"+String(type),arguments);
        }
    };

    // An explicit parameter can identify a method, even after other
    // arguments. For a theorem application also count all required names.
    template<class Hidden>
    Conclusion record(Output& out,Id node,View full,View prefix,Hidden hidden) const {
        auto dot=full.rfind('.');
        View owner=dot==View::npos ? View{} : full.substr(0,dot);
        size_t i=start;
        Id arguments=0;
        View method;
        while (i<row.size()) {
            View v=row.text(i);
            if (v!="(" && v!="[" && v!="{" && v!="⦃") break;
            size_t stop=group(i);
            if (stop>=row.size()) return {};
            if (v=="(") {
                size_t colon=parameter(i,stop,arguments);
                if (!owner.empty() && colon<stop) {
                    auto type=annotation(colon+1,stop);
                    if (names_owner(owner,prefix,type)) method=type;
                }
            }
            i=stop+1;
        }
        if (!method.empty()) {
            auto head=method.substr(0,method.find('.'));
            if (!head.empty() && !hidden(head) && !shadowed(head,i)) out.define(node,"lean:receiver");
        }
        if (arguments==missing || row.text(i)!=":") return {};
        size_t end=i+1;
        while (end<row.size() && row.text(end)!=":=") ++end;
        if (end==row.size()) return {};
        View type=application(i+1,end);
        if (type.empty()) type=connective(i+1,end);
        if (type.empty() || hidden(type) || shadowed(type,i)) return {};
        bool logical=type=="Iff" || type=="And";
        if (arguments && !logical) return {};
        Conclusion result{type,arguments};
        result.publish(out,node);
        return logical ? result : Conclusion{};
    }
};
}
