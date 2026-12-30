#pragma once
#include "native_diagnostic.hpp"
#include "facts.hpp"
#include "scripts_perl.hpp"
#include <algorithm>
#include <string_view>

namespace ct::scripts {
using View=std::string_view;
using String=std::string;
constexpr size_t none=View::npos;
struct Invalid {};
enum class Lang { lua, ps, ruby, r, vb, vba, matlab, perl, gd, elixir, delphi };
struct Rule { View suffix, provider; Lang lang; };
constexpr Rule rules[]={
    {".lua","native-lua",Lang::lua}, {".luau","native-lua",Lang::lua},
    {".ps1","native-powershell",Lang::ps},
    {".psm1","native-powershell",Lang::ps}, {".rb","native-ruby",Lang::ruby},
    {".r","native-r",Lang::r}, {".R","native-r",Lang::r},
    {".vb","native-vbnet",Lang::vb}, {".bas","native-vba",Lang::vba},
    {".vba","native-vba",Lang::vba}, {".m","native-matlab",Lang::matlab},
    {".pl","native-perl",Lang::perl}, {".pm","native-perl",Lang::perl},
    {".gd","native-gdscript",Lang::gd}, {".ex","native-elixir",Lang::elixir},
    {".exs","native-elixir",Lang::elixir}, {".pas","native-delphi",Lang::delphi},
    {".dpr","native-delphi",Lang::delphi}
};

// Route by exact extension without consulting the filesystem or executing the file.
inline const Rule* rule(View path) {
    for (auto& r:rules) if (path.ends_with(r.suffix)) return &r;
    return nullptr;
}

inline bool basic(Lang lang) { return lang==Lang::vb || lang==Lang::vba; }
inline bool alpha(unsigned char c) {
    return (c>='a' && c<='z') || (c>='A' && c<='Z') || c=='_' || c>=128;
}
inline bool digit(char c) { return c>='0' && c<='9'; }
inline char lower(char c) { return c>='A' && c<='Z' ? c-'A'+'a' : c; }

// ASCII-only case folding leaves UTF-8 offsets intact for visual coordinates.
inline bool equal_fold(View a,View b) {
    return a.size()==b.size() && std::equal(a.begin(),a.end(),b.begin(),
        [](char x,char y){ return lower(x)==lower(y); });
}

struct Token {
    View text;
    Id line,column;
    bool identifier,literal;
    size_t mate=none;
};

class Lexer {
    View input;
    Lang lang;
    size_t pos=0;
    Id line=1,column=1;
    std::vector<Token> out;
    std::vector<size_t> open;
    char at(size_t n=0) const { return pos+n<input.size() ? input[pos+n] : '\0'; }
    bool starts(View s) const { return input.substr(pos).starts_with(s); }
    bool newline() const { return at()=='\r' || at()=='\n'; }

    // Count UTF-16 code units and normalize CRLF solely for reporting locations.
    void step() {
        if (!at()) throw Invalid{};
        unsigned char c=input[pos++];
        if (c=='\r' || c=='\n') {
            if (c=='\r' && at()=='\n') ++pos;
            ++line;
            column=1;
        } else if ((c&192)!=128) column+=1+(c>=240);
    }
    void advance(size_t count) { while (count--) step(); }
    void skip_line() { while (at() && !newline()) step(); }

    // Limit delimiter length so matching repeated near-misses remains bounded.
    void until(View close,bool first_column=false) {
        while ((!starts(close)) || (first_column && column!=1)) step();
        advance(close.size());
    }

    // Lua long literals/comments must close with exactly the same number of '=' signs.
    bool long_bracket() {
        if (at()!='[') return false;
        size_t n=1;
        while (at(n)=='=') if (++n>128) throw Invalid{};
        if (at(n)!='[') return false;
        advance(n+1);
        until("]"+String(n-1,'=')+"]");
        return true;
    }

    // Ruby document markers start in column one and end at a word boundary
    // made of whitespace or EOF. In particular, =ending is still document text.
    bool ruby_marker(View marker) const {
        if (column!=1 || !starts(marker)) return false;
        char next=at(marker.size());
        return !next || View(" \t\r\n\f\v").find(next)!=none;
    }

    // A MATLAB block delimiter must be alone on its line. An inline %{
    // is an ordinary line comment and must not hide subsequent functions.
    bool matlab_marker(View marker) const {
        if (!starts(marker)) return false;
        size_t first=pos;
        while (first && (input[first-1]==' ' || input[first-1]=='\t')) --first;
        if (first && input[first-1]!='\n' && input[first-1]!='\r') return false;
        size_t end=marker.size();
        while (at(end)==' ' || at(end)=='\t') ++end;
        return !at(end) || at(end)=='\r' || at(end)=='\n';
    }

    // Skip line and region comments before any identifier is examined.
    bool comment() {
        if (lang==Lang::lua) {
            if (!starts("--")) return false;
            advance(2);
            if (!long_bracket()) skip_line();
        } else if (basic(lang)) {
            if (at()!='\'' && !(equal_fold(input.substr(pos,3),"rem") &&
                (at(3)==' ' || at(3)=='\t' || at(3)=='\n' || at(3)=='\r'))) return false;
            skip_line();
        } else if (lang==Lang::delphi) {
            if (starts("//")) skip_line();
            else if (at()=='{') { step(); until("}"); }
            else if (starts("(*")) { advance(2); until("*)"); }
            else return false;
        } else if (lang==Lang::matlab) {
            if (matlab_marker("%{")) {
                advance(2);
                // An inner closing marker leaves the enclosing comment active.
                size_t nesting=1;
                while (nesting) {
                    if (matlab_marker("%{")) { ++nesting; advance(2); }
                    else if (matlab_marker("%}")) { --nesting; advance(2); }
                    else step();
                }
            }
            else if (at()=='%' || starts("...")) skip_line();
            else return false;
        } else if (lang==Lang::ps && starts("<#")) {
            advance(2);
            until("#>");
        } else if (lang==Lang::ruby && ruby_marker("=begin")) {
            advance(6);
            while (!ruby_marker("=end")) step();
            skip_line();
        } else if (lang==Lang::perl && column==1 && at()=='=' && alpha(at(1))) {
            step();
            until("=cut",true);
            skip_line();
        } else if (at()=='#') skip_line();
        else return false;
        return true;
    }

    // Literal tokens remain opaque, including interpolations and embedded commands.
    void quoted() {
        Id row=line,col=column;
        char c=at();
        if ((lang==Lang::gd || lang==Lang::elixir) && at(1)==c && at(2)==c) {
            advance(3);
            until(String(3,c));
            return;
        }
        bool doubled=basic(lang) || lang==Lang::delphi || lang==Lang::matlab || lang==Lang::ps;
        step();
        while (at()) {
            if (at()==c) {
                step();
                if (!doubled || at()!=c) return;
                step();
            } else {
                if ((!doubled && at()=='\\') || (lang==Lang::ps && c=='"' && at()=='\x60')) step();
                step();
            }
        }
        throw SourceFailure("UNTERMINATED_LITERAL",row,col);
    }

    // Luau permits another interpolated string inside a placeholder. Keep
    // both levels opaque, even if a nested literal contains a brace or end.
    void interpolated(unsigned depth=0) {
        if (depth>=32) throw Invalid{};
        step();
        size_t braces=0;
        while (at()) {
            if (!braces) {
                if (at()=='`') { step(); return; }
                if (at()=='{') ++braces;
                if (at()=='\\') step();
                step();
            } else if (at()=='`') interpolated(depth+1);
            else if (at()=='"' || at()=='\'') quoted();
            else if (!comment() && !long_bracket()) {
                if (at()=='{') ++braces;
                else if (at()=='}') --braces;
                step();
            }
        }
        throw Invalid{};
    }

    View previous(size_t n=1) const { return out.size()<n ? View{} : out[out.size()-n].text; }

    struct HereDoc { View marker; bool indented; };
    std::vector<HereDoc> pending;

    // A heredoc starts on the next physical line. Arguments and closing
    // parentheses after the marker still belong to the current expression.
    bool heredoc() {
        // 1<<BITS and $count<<width() are shifts, while print $fh <<EOF
        // introduces a body after the output handle.
        View left=previous();
        if (left==")" || left=="]" || (left.size()==1 && digit(left.front()))) return false;
        if (previous(2)=="$" && previous(3)!="print" && previous(3)!="printf") return false;
        if (!out.empty() && out.back().literal) return false;
        if (left=="}") {
            // A closed hash subscript is a value. A braced file handle
            // immediately after print/printf can still precede a heredoc.
            auto open=out.back().mate;
            if (!open || (out[open-1].text!="print" && out[open-1].text!="printf")) return false;
        }
        bool indent=at(2)=='~';
        size_t n=indent ? 3 : 2;
        size_t begin=n;
        while (at(n)==' ' || at(n)=='\t') ++n;
        char quote=at(n);
        View marker;
        if (quote=='\'' || quote=='"' || quote=='`') {
            begin=++n;
            while (at(n)!=quote) {
                if (!at(n) || at(n)=='\n' || at(n)=='\r' || n-begin>=1024) throw Invalid{};
                ++n;
            }
            marker=input.substr(pos+begin,n-begin);
            ++n;
        } else {
            if (begin!=n || !alpha(at(n))) return false;
            while (alpha(at(n)) || digit(at(n))) ++n;
            if (n-begin>1024) throw Invalid{};
            marker=input.substr(pos+begin,n-begin);
        }
        pending.push_back({marker,indent});
        advance(n);
        return true;
    }

    // Consume queued bodies in declaration order, on whole-line boundaries.
    void bodies() {
        for (auto [marker,indent]:pending) {
            for (;;) {
                step();
                if (indent) while (at()==' ' || at()=='\t') step();
                size_t start=pos;
                skip_line();
                if (input.substr(start,pos-start)==marker) break;
            }
        }
        pending.clear();
    }

    // Reuse the main scanner for CRLF normalization and UTF-16 columns.
    bool perl_literal(size_t length) {
        if (length==none) throw Invalid{};
        size_t end=pos+length;
        while (pos<end) step();
        return length!=0;
    }

    // Treat punctuation scalars as values before '#' or a quote starts a new
    // token, or an operator-like name such as $! makes division look like a match.
    bool perl_symbol() {
        constexpr View punctuation=R"perl(#]"'!+&?~|=-*)perl";
        if (at()=='$' && punctuation.find(at(1))!=none) return perl_literal(2);
        if (starts("<<")) return heredoc();
        if (at()!='/') return false;
        if (!perl::match_position(previous(),previous(2))) return false;
        View tail=input.substr(pos);
        return perl_literal(perl::modifiers(tail,perl::part(tail,0,'/')));
    }

    // Recognize language-specific word characters only in identifiers.
    bool continuation() const {
        if (alpha(at()) || digit(at())) return true;
        if (lang==Lang::ps && at()=='-' && alpha(at(1))) return true;
        if (lang==Lang::r && at()=='.') return true;
        return (lang==Lang::ruby || lang==Lang::elixir) && (at()=='?' || at()=='!') && at(1)!='=';
    }

    // In Ruby's method-name position an adjacent '=' names a writer.
    // Whitespace before '=' instead starts an endless method body.
    bool ruby_writer() const {
        if (lang!=Lang::ruby || at()!='=' || at(1)=='=' || at(1)=='~' || at(1)=='>') return false;
        size_t n=out.size();
        return (n && out.back().text=="def") ||
               (n>=3 && out[n-3].text=="def" && out[n-2].text=="self" && out[n-1].text==".");
    }

    // Balanced delimiters allow constant-time skips across signatures and arrays.
    void push(Token token) {
        if (out.size()>=1024*1024) throw Invalid{};
        auto text=token.text;
        if (!token.literal && text.size()==1) {
            auto i=View(")]}").find(text[0]);
            if (i!=none) {
                if (open.empty() || out[open.back()].text[0]!=View("([{")[i])
                    throw SourceFailure("UNMATCHED_DELIMITER",token.line,token.column);
                token.mate=open.back();
                out[open.back()].mate=out.size();
                open.pop_back();
            } else if (View("([{").find(text[0])!=none) open.push_back(out.size());
        }
        out.push_back(token);
    }
public:
    Lexer(View text,Lang language):input(text),lang(language) {}

    // The source buffer is borrowed only for this scan. No literal is copied into a node.
    std::vector<Token> run() {
        while (pos<input.size()) {
            if (!pending.empty() && newline()) { bodies(); continue; }
            if (newline() || at()==' ' || at()=='\t' || at()=='\f') { step(); continue; }
            if (comment()) continue;
            size_t start=pos;
            Token t{{},line,column,false,false};
            if (lang==Lang::perl && perl_symbol()) t.literal=true;
            else if (lang==Lang::lua && at()=='`') {
                interpolated();
                t.literal=true;
            } else if (lang==Lang::lua && long_bracket()) t.literal=true;
            else if (lang==Lang::ps && at()=='@' && (at(1)=='"' || at(1)=='\'')) {
                String end{at(1),'@'};
                advance(2);
                until(end,true);
                t.literal=true;
            } else if (lang==Lang::matlab && at()=='\'' && pos &&
                       (alpha(input[pos-1]) || digit(input[pos-1]) || input[pos-1]==')')) step();
            else if (at()=='"' || at()=='\'' ||
                    (at()=='\x60' && (lang==Lang::ruby || lang==Lang::perl || lang==Lang::r))) {
                quoted();
                t.literal=true;
            } else if (alpha(at())) {
                t.identifier=true;
                while (continuation()) step();
                if (ruby_writer()) step();
                if (pos-start>1024) throw Invalid{};
                if (lang==Lang::perl) {
                    View op=input.substr(start,pos-start);
                    size_t length=perl::quoted(op,input.substr(pos),previous(),previous(2));
                    t.literal=perl_literal(length);
                    t.identifier=!t.literal;
                }
            } else if (lang==Lang::ruby && (starts("=~") || starts("=>"))) {
                // Joining only adjacent bytes keeps "= ~value" an assignment.
                advance(2);
            } else if (starts("<-") || starts("->") || starts("::") || starts("==")) advance(2);
            else step();
            t.text=input.substr(start,pos-start);
            push(t);
        }
        if (!pending.empty()) throw SourceFailure("UNTERMINATED_HEREDOC",line,column);
        if (!open.empty()) {
            const auto& token=out[open.back()];
            throw SourceFailure("UNMATCHED_DELIMITER",token.line,token.column);
        }
        return std::move(out);
    }
};
}
