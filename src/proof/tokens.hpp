#pragma once
#include "documents.hpp"

namespace ct::documents::proof {
enum class Language { lean, agda, idris };

struct Token {
    View name;
    Pos pos;
};

struct Row : std::vector<Token> {
    View leading_literal{};
    Token local_keyword{};
    View text(size_t i) const { return i<size() ? (*this)[i].name : View{}; }
};

// Keep notation next to a term (‖f x‖, ∀n, a≤b) separate from Unicode
// identifiers. Match the letter and subscript ranges of Lean's Init.Meta.
inline bool lean_letter(View unit,bool initial) {
    unsigned c=static_cast<unsigned char>(unit.front());
    if (c<128) {
        if ((c>='A' && c<='Z') || (c>='a' && c<='z') || c=='_') return true;
        return !initial && ((c>='0' && c<='9') || c=='\'' || c=='!' || c=='?');
    }
    size_t width=c>=240 ? 4 : (c>=224 ? 3 : 2);
    if (unit.size()<width) return false;
    c&=127>>width;
    for (size_t i=1;i<width;++i) c=(c<<6)|(unit[i]&63);
    if (!initial && ((c>=0x2080 && c<=0x2089) || (c>=0x2090 && c<=0x209c) ||
                     (c>=0x1d62 && c<=0x1d6a) || c==0x2c7c)) return true;
    return (c>=0x391 && c<=0x3a9 && c!=0x3a0 && c!=0x3a3) ||
           (c>=0x3b1 && c<=0x3fb && c!=0x3bb) || (c>=0x1f00 && c<=0x1ffe) ||
           (c>=0x2100 && c<=0x214f) || (c>=0x1d49c && c<=0x1d59f);
}

// Require a valid initial letter, except for Lean's escaped identifiers.
inline bool lean_identifier(View name) {
    return !name.empty() && name!="_" && (name.starts_with("«") || lean_letter(name,true));
}

// Preserve apostrophes, Unicode letters and qualified paths. An Agda name
// can contain operators, notably the hyphens in ordinary theorem names.
inline bool identifier(View name) {
    if (name.empty() || name.front()=='.' || name=="_" || name=="→" || name=="⇒" ||
        name=="←" || name=="λ" || name=="∀" || name=="∃") return false;
    auto c=static_cast<unsigned char>(name.front());
    return (word(c) && !(c>='0' && c<='9') && c!='-');
}

// Scan one borrowed line at a time. Block comments may nest and string
// delimiters may span rows. No comment or literal body reaches the binder.
class Lexer {
    Language language;
    size_t depth=0;
    size_t quotation=0;
    bool tactic_template=false;
    Row quoted;
    View close;
    bool escaped=false;

    // A Lean raw string starts with r and a matching number of hashes.
    // The closing delimiter is described by its length, not copied.
    size_t raw=0;
    void skip_string(View& line) {
        if (raw) {
            auto quote=line.find('"');
            if (quote==View::npos) { line={}; return; }
            line.remove_prefix(quote+1);
            size_t count=0;
            while (count<line.size() && count+1<raw && line[count]=='#') ++count;
            if (count+1==raw) { line.remove_prefix(count); raw=0; }
        } else if (line.starts_with(close)) {
            line.remove_prefix(close.size());
            close={};
        } else if (escaped && line.front()=='\\' && line.size()>1) line.remove_prefix(2);
        else line.remove_prefix(1);
    }

    // Distinguish primed notation (×', ∑', =') from a character immediately
    // after an operator, as in x='a'. Escapes still go through skip_string.
    static bool primed_operator(View line,size_t width) {
        if (width==1 && line.front()!='=') return false;
        if (width>=line.size() || line[width]!='\'') return false;
        size_t next=width+1;
        if (next==line.size()) return true;
        if (line[next]=='\\') return false;
        ++next;
        while (next<line.size() && (line[next]&192)==128) ++next;
        return next==line.size() || line[next]!='\'';
    }

    // A dot joins actual identifier components. Keep .proj as one token
    // so projections cannot resolve to bare globals. Stop before .{u}.
    static size_t lean_width(View line) {
        size_t n=0;
        while (n<line.size()) {
            auto rest=line.substr(n);
            if (rest.front()=='.') {
                if (rest.size()<2 || (!rest.substr(1).starts_with("«") &&
                                      !lean_letter(rest.substr(1),true))) break;
                ++n;
                continue;
            }
            if (rest.starts_with("«")) {
                auto end=rest.find("»",2);
                if (end==View::npos) throw Invalid{};
                n+=end+2;
                continue;
            }
            bool letter=lean_letter(rest,false);
            if (!letter && n) break;
            ++n;
            while (n<line.size() && (line[n]&192)==128) ++n;
            if (!letter) {
                if (primed_operator(line,n)) ++n;
                break;
            }
        }
        return n ? n : 1;
    }

    // Agda allows infix symbols even in the middle of names such as
    // +-assoc, _<_, x≡y and _,_. Only layout and structural delimiters split them.
    static size_t agda_width(View line) {
        size_t n=0;
        while (n<line.size() && !space(line[n]) && View("(){};\"").find(line[n])==View::npos) {
            if (line.substr(n).starts_with("--")) break;
            ++n;
        }
        return n ? n : 1;
    }

    // Split keywords and delimiters while keeping a dotted identifier intact.
    size_t width(View line) const {
        if (language==Language::agda) return agda_width(line);
        if (language==Language::lean && line.starts_with("<->")) return 3;
        if (line.starts_with(":=") || line.starts_with("=>") || line.starts_with("->")) return 2;
        if (language==Language::lean) return lean_width(line);
        if (!word(line.front()) && line.front()!='.') return 1;
        size_t n=0;
        while (n<line.size()) {
            char c=line[n];
            if (c=='-' && (line.substr(n).starts_with("->") || line.substr(n).starts_with("--"))) break;
            if (word(c) || c=='.' || c=='\'' || c=='?' || c=='!') ++n;
            else break;
        }
        return n ? n : 1;
    }

    // A syntax quotation describes output of a macro. Its declarations
    // are not in scope where the macro is defined. Work on lexed tokens
    // so parentheses in comments, escaped names and literals have no effect.
    void skip_quotations(Row& row) {
        size_t kept=0;
        for (size_t i=0;i<row.size();++i) {
            View name=row[i].name;
            if (quotation) {
                if (name=="(") ++quotation;
                if (name==")") --quotation;
                if (tactic_template && quotation) quoted.push_back(row[i]);
                if (!quotation) tactic_template=false;
            } else if (name=="`" && row.text(i+1)=="(" &&
                       name.data()+1==row[i+1].name.data()) {
                quotation=1;
                tactic_template=(row.text(i+2)=="tactic" && row.text(i+3)=="|");
                i+=tactic_template ? 3 : 1;
            } else row[kept++]=row[i];
        }
        row.resize(kept);
    }

public:
    explicit Lexer(Language lang):language(lang) {}
    const Row& tactic_terms() const { return quoted; }

    // Advance strictly in source order to preserve UTF-16 graph columns.
    void scan(View line,Lines& lines,Row& row) {
        row.clear();
        row.leading_literal={};
        row.local_keyword={};
        quoted.clear();
        if (line.starts_with("\xef\xbb\xbf")) line.remove_prefix(3);
        View begin=language==Language::lean ? "/-" : "{-";
        View end=language==Language::lean ? "-/" : "-}";
        while (!line.empty()) {
            if (!close.empty() || raw) { skip_string(line); continue; }
            if (line.starts_with(begin)) { ++depth; line.remove_prefix(2); continue; }
            if (depth) {
                if (line.starts_with(end)) { --depth; line.remove_prefix(2); }
                else line.remove_prefix(1);
                continue;
            }
            if (space(line.front())) { line.remove_prefix(1); continue; }
            if (line.starts_with("--") || (language==Language::idris && line.starts_with("|||"))) break;
            if (language==Language::lean && line.front()=='r') {
                auto quote=line.find_first_not_of('#',1);
                if (quote!=View::npos && line[quote]=='"') {
                    raw=quote;
                    line.remove_prefix(quote+1);
                    continue;
                }
            }
            // Lean appends a proof of bounds with xs[i]'h. The apostrophe
            // is punctuation here, not the beginning of a character literal.
            if (language==Language::lean && line.front()==39 && !row.empty() &&
                row.back().name=="]" && row.back().name.data()+1==line.data()) {
                line.remove_prefix(1);
                continue;
            }
            if (line.front()=='"' || line.front()==39) {
                // Only retain the first fixed keyword of a named Lean syntax rule.
                // Never tokenize its literal as an expression.
                if (language==Language::lean && line.front()=='"' && row.size()>=6 &&
                    row.text(row.size()-6)=="syntax" && row.leading_literal.empty()) {
                    size_t stop=line.find('"',1);
                    if (stop!=View::npos) {
                        auto literal=line.substr(1,stop-1);
                        while (literal.ends_with(' ')) literal.remove_suffix(1);
                        row.leading_literal=literal;
                    }
                }
                // Keep a literal label for local syntax without registering
                // the spelling as a global Lean term.
                if (language==Language::lean && line.front()=='"' && row.size()==2 &&
                    (row.text(0)=="local" || row.text(0)=="scoped") &&
                    (row.text(1)=="notation" || row.text(1)=="macro")) {
                    size_t stop=line.find('"',1);
                    if (stop>1 && stop<=1025) {
                        auto label=line.substr(1,stop-1);
                        row.local_keyword={label,lines.location(label)};
                    }
                }
                close=line.substr(0,language==Language::idris && line.starts_with("\"\"\"") ? 3 : 1);
                escaped=close.size()==1;
                line.remove_prefix(close.size());
                continue;
            }
            auto name=line.substr(0,width(line));
            if (name.size()>1024 || row.size()>=16384) throw Invalid{};
            row.push_back({name,lines.location(name)});
            line.remove_prefix(name.size());
        }
        if (language==Language::lean) skip_quotations(row);
    }

    // Reject partial files atomically, as with the other document providers.
    void finish() const {
        if (depth || quotation || !close.empty() || raw) throw Invalid{};
    }
};
}
