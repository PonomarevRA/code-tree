#pragma once
#include "host_literals.hpp"
#include "symbols.hpp"

namespace ct::queries {
// Python joins adjacent constant string tokens before the call runs.
// Buffer only a possible continuation and preserve the source of every byte.
class PythonLiterals {
    using View=std::string_view;
    View text;
    Literal pending{};
    size_t expected=View::npos;
    bool multiline=false;

    // Comments may separate fragments inside a parenthesized argument.
    // Elsewhere an unescaped newline starts a different statement.
    size_t continuation(size_t pos) const {
        while (pos<text.size()) {
            if (text[pos]=='#' && multiline) pos=text.find_first_of("\r\n",pos);
            else if (text.substr(pos).starts_with("\\\n")) pos+=2;
            else if (text.substr(pos).starts_with("\\\r\n")) pos+=3;
            else if (text[pos]==' ' || text[pos]=='\t' ||
                     (multiline && (text[pos]=='\r' || text[pos]=='\n'))) ++pos;
            else break;
        }
        if (pos>=text.size()) return View::npos;
        auto p=pos;
        if (View("rRuU").find(text[p])!=View::npos) ++p;
        if (p<text.size() && (text[p]=='\'' || text[p]=='"')) return pos;
        return View::npos;
    }
public:
    explicit PythonLiterals(View source):text(source) {}

    // A skipped dynamic or invalid token breaks the sequence. Never join
    // across a gap or send a truncated prefix to the expression parser.
    const Literal* accept(const Literal& part) {
        bool join=part.start==expected;
        if (!join) {
            auto start=part.start>512?part.start-512:0;
            auto before=symbols::trim(text.substr(start,part.start-start));
            multiline=before.ends_with('(') || before.ends_with(',') || before.ends_with("pattern=");
        }
        expected=continuation(part.end);
        if (!join) {
            if (expected==View::npos) return &part;
            pending=part;
        } else {
            if (pending.value.size()+part.value.size()>16384) {
                expected=View::npos;
                return nullptr;
            }
            pending.value+=part.value;
            pending.end=part.end;
            pending.offsets.pop_back();
            pending.offsets.insert(pending.offsets.end(),part.offsets.begin(),part.offsets.end());
        }
        return expected==View::npos?&pending:nullptr;
    }
};
}
