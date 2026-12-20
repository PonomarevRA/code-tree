#pragma once
#include "model.hpp"
#include <string_view>

namespace ct::modern {
using View=std::string_view;
using String=std::string;
using Index=size_t;
// The lexer caps token count at 2^21. A 32-bit mate leaves room for the
// logical line break without growing the token or changing source positions.
constexpr Id none=UINT32_MAX;
enum class Lang { rust, kotlin, php, dart, swift, groovy, scala, unknown };
struct Invalid {};
struct Token {
    View text;
    Id line,column;
    Id end=none;
    bool breakBefore=false;
};

inline bool first(unsigned char c) {
    return c=='_' || c=='$' || (c>='a' && c<='z') || (c>='A' && c<='Z') || c>=128;
}
inline bool digit(char c) { return c>='0' && c<='9'; }
inline bool part(char c) { return first(c) || digit(c); }

// Tokens borrow exactly one validated UTF-8 file. Quoted values are represented
// by an empty token so that f("...") still counts as a one-argument call.
class Lexer {
    View source;
    Lang lang;
    Index pos=0;
    Id line=1,column=1;
    std::vector<Token> tokens;
    std::vector<Index> stack;
    bool markup=false,breakBefore=false;

    char at(Index n=0) const { return n<source.size()-pos ? source[pos+n] : '\0'; }
    bool starts(View s) const { return source.substr(pos).starts_with(s); }

    // Count UTF-16 columns for source coordinates, including in skipped text.
    void step() {
        if (pos==source.size()) throw Invalid{};
        unsigned char c=source[pos++];
        if (c=='\r' || c=='\n') {
            if (c=='\r' && at()=='\n') ++pos;
            ++line;
            column=1;
        } else if ((c&192)!=128) column+=1+(c>=240);
    }
    void advance(Index n) { while (n--) step(); }

    // Nested block comments are permitted in Rust, Kotlin, Dart, Scala and Swift.
    void comment() {
        bool nested=lang!=Lang::groovy && lang!=Lang::php;
        Index level=1;
        advance(2);
        while (level) {
            if (starts("*/")) { --level; advance(2); }
            else if (nested && starts("/*")) { ++level; advance(2); }
            else step();
        }
    }

    // Match r#"..."# and Swift #"..."# without exposing internal quote marks.
    // A Rust raw identifier such as r#type is not a string.
    bool raw() {
        Index offset=0;
        if (lang==Lang::rust) {
            if (at()=='b' || at()=='c') ++offset;
            if (at(offset++)!='r') return false;
        } else if (lang!=Lang::swift || at()!='#') return false;
        Index start=offset;
        while (at(offset)=='#') {
            if (offset-start==255) throw Invalid{};
            ++offset;
        }
        if (at(offset)!='"' && !(lang==Lang::swift && at(offset)=='/')) return false;
        advance(offset);
        Index width=lang==Lang::swift && starts("\"\"\"") ? 3 : 1;
        String close=String(width,at())+String(offset-start,'#');
        advance(width);
        while (!starts(close)) step();
        advance(close.size());
        return true;
    }

    // Interpolations are opaque. Balance their code only to find the true end
    // of a containing string, including nested quotes, comments and templates.
    void interpolation(char open,char close,unsigned depth) {
        step();
        Index level=1;
        while (level) {
            if (starts("/*")) comment();
            else if (starts("//")) { while (at()!='\n' && at()!='\r') step(); }
            else if (at()=='\'' || at()=='"') quote(at(),depth+1);
            else {
                if (at()==open) ++level;
                if (at()==close) --level;
                step();
            }
        }
    }

    // Keep raw Dart strings, multiline blocks and escaped quotes separate.
    void quote(char delimiter,unsigned depth=0,bool dart_raw=false) {
        if (depth>64) throw Invalid{};
        bool triple=lang!=Lang::php && lang!=Lang::rust && at(1)==delimiter && at(2)==delimiter;
        Index width=triple ? 3 : 1;
        bool dollar=lang==Lang::dart || (delimiter=='"' && (lang==Lang::kotlin ||
                    lang==Lang::scala || lang==Lang::groovy || lang==Lang::php));
        advance(width);
        while (at()!=delimiter || (triple && (at(1)!=delimiter || at(2)!=delimiter))) {
            if (!dart_raw && dollar && starts("${")) { step(); interpolation('{','}',depth); }
            else if (lang==Lang::php && delimiter=='"' && starts("{$")) interpolation('{','}',depth);
            else if (lang==Lang::swift && starts("\\(")) { step(); interpolation('(',')',depth); }
            else {
                if (!dart_raw && at()=='\\' && !(triple && (lang==Lang::kotlin || lang==Lang::scala))) step();
                step();
            }
        }
        advance(width);
    }

    // A lifetime has no closing apostrophe, unlike a Rust character literal.
    bool lifetime() const {
        if (lang!=Lang::rust || at()!='\'' || !first(at(1))) return false;
        Index i=2;
        while (part(at(i))) ++i;
        return at(i)!='\'';
    }

    // PHP nowdocs and heredocs can contain arbitrary function-shaped text.
    void heredoc() {
        advance(3);
        while (at()==' ' || at()=='\t') step();
        char quote=at()=='\'' || at()=='"' ? at() : 0;
        if (quote) step();
        auto start=pos;
        while (part(at())) step();
        auto marker=source.substr(start,pos-start);
        if (marker.empty() || marker.size()>512 || (quote && at()!=quote)) throw Invalid{};
        if (quote) step();
        for (;;) {
            while (at()!='\n' && at()!='\r') step();
            step();
            while (at()==' ' || at()=='\t') step();
            if (starts(marker) && !part(at(marker.size()))) { advance(marker.size()); return; }
        }
    }

    // Pair each opening delimiter once to skip balanced arguments in constant time.
    void emit(Token t) {
        if (tokens.size()>=2*1024*1024) throw Invalid{};
        if (t.text=="(" || t.text=="[" || t.text=="{") stack.push_back(tokens.size());
        if (t.text==")" || t.text=="]" || t.text=="}") {
            if (stack.empty()) throw Invalid{};
            auto& open=tokens[stack.back()];
            stack.pop_back();
            if ((t.text==")" && open.text!="(") || (t.text=="]" && open.text!="[") ||
                (t.text=="}" && open.text!="{")) throw Invalid{};
            open.end=Id(tokens.size());
        }
        tokens.push_back(t);
    }

    // Slashy strings and regexes may contain identifier-shaped text.
    // A slash after an ordinary operand remains arithmetic division.
    bool slash_literal() const {
        if (at()!='/' || (lang!=Lang::groovy && lang!=Lang::swift)) return false;
        if (tokens.empty()) return true;
        View before=tokens.back().text;
        if (before=="return" || before=="case" || before=="=>") return true;
        return before.size()==1 && View("=~([{,;:!?").find(before.front())!=View::npos;
    }

    // Lex a PHP script only inside its tags. No include, plugin or interpreter runs.
    void token() {
        if (markup) {
            if (starts("<?php")) { advance(5); markup=false; }
            else if (starts("<?=")) { advance(3); markup=false; }
            else step();
            return;
        }
        if (lang==Lang::php && starts("?>")) { advance(2); markup=true; return; }
        // Line breaks in block comments and strings affect physical positions
        // only. Record separators here, outside those nested scanners.
        if (static_cast<unsigned char>(at())<=32) {
            if (at()=='\n' || at()=='\r') breakBefore=true;
            step();
            return;
        }
        if (starts("//") || (lang==Lang::php && at()=='#' && at(1)!='[')) {
            while (at() && at()!='\n' && at()!='\r' && !(lang==Lang::php && starts("?>"))) step();
            return;
        }
        if (starts("/*")) { comment(); return; }
        Token t{{},line,column,none,breakBefore};
        breakBefore=false;
        auto begin=pos;
        if (lang==Lang::php && starts("<<<")) heredoc();
        else if (slash_literal()) quote('/');
        else if (lifetime()) { step(); while (part(at())) step(); }
        else if (lang==Lang::dart && at()=='r' && (at(1)=='"' || at(1)=='\'')) { step(); quote(at(),0,true); }
        else if (at()=='\'' || at()=='"' || at()=='`') quote(at());
        else if (lang==Lang::groovy && starts("$/")) {
            advance(2);
            while (!starts("/$")) step();
            advance(2);
        } else if (!raw()) {
            if (first(at()) || digit(at())) { while (part(at())) step(); }
            else if (starts("::") || starts("->") || starts("=>") || starts("?.") || starts("==")) advance(2);
            else step();
            t.text=source.substr(begin,pos-begin);
        }
        emit(t);
    }
public:
    Lexer(View text,Lang kind):source(text),lang(kind),markup(kind==Lang::php) {}

    // Incomplete regions invalidate the whole file, never a partial graph.
    std::vector<Token> run() {
        while (pos<source.size()) token();
        if (!stack.empty()) throw Invalid{};
        return std::move(tokens);
    }
};
}
