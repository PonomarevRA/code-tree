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

    // Reject an infix conclusion such as T x = T y or T x → T y. A
    // lambda argument consumes the rest of a type application.
    View application(size_t begin,size_t end) const {
        View name=row.text(begin);
        if (begin>=end || name.empty() || name.front()<'A' || name.front()>'Z' ||
            name.find('.')!=View::npos || name=="Type" || name=="Prop" || name=="Sort") return {};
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

    // A top-level iff supplies a type only for a completed proposition.
    // An arrow, quantifier or binder could enclose the entire equivalence.
    bool equivalence(size_t begin,size_t end) const {
        bool found=false;
        for (size_t i=begin;i<end;++i) {
            View v=row.text(i);
            if (v=="(" || v=="[" || v=="{" || v=="⦃") {
                i=group(i);
                if (i>=end) return false;
            } else if (v=="↔") {
                if (found || i==begin || i+1==end) return false;
                found=true;
            } else if (v=="→" || v=="->" || v=="∀" || v=="∃" || v=="forall" ||
                       v=="λ" || v=="fun" || v=="let" || v=="if" || v=="match" ||
                       v=="by" || v=="show" || v=="=>" || v=="," || v=="$" || v==";") return false;
        }
        return found;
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

public:
    Signature(const Row& line,size_t first):row(line),start(first) {}

    // The receiver can occur after other arguments, as in Finset.image.
    // Only metadata for a direct member of the identified type is useful.
    template<class Hidden>
    void record(Output& out,Id node,View full,Hidden hidden) const {
        auto dot=full.rfind('.');
        View owner=dot==View::npos ? View{} : full.substr(0,dot);
        size_t i=start;
        bool explicit_arg=false,method=false;
        while (i<row.size()) {
            View v=row.text(i);
            if (v!="(" && v!="[" && v!="{" && v!="⦃") break;
            size_t stop=group(i);
            if (stop>=row.size()) return;
            if (v=="(") {
                explicit_arg=true;
                if (owner.empty() || owner.find('.')!=View::npos) return;
                size_t colon=i+1;
                while (colon<stop && row.text(colon)!=":") ++colon;
                if (colon<stop && application(colon+1,stop)==owner) method=true;
            }
            i=stop+1;
        }
        if (explicit_arg) {
            if (method && !hidden(owner) && !shadowed(owner,i)) out.define(node,"lean:receiver");
            return;
        }
        if (row.text(i)!=":") return;
        size_t end=i+1;
        while (end<row.size() && row.text(end)!=":=") ++end;
        if (end==row.size()) return;
        View type=application(i+1,end);
        if (type.empty() && equivalence(i+1,end)) type="Iff";
        if (!type.empty() && !hidden(type) && !shadowed(type,i))
            out.define(node,"lean:result:"+String(type));
    }
};
}
