#pragma once
#include "model.hpp"
#include <algorithm>
#include <memory>
#include <map>
#include <sys/mman.h>
#include <cctype>
#include <stdexcept>
#include <string_view>
#include <unordered_set>

namespace ct::cs {
using View = std::string_view;
using Names = std::unordered_set<View>;
using Index = std::size_t;
constexpr Index none = View::npos;

inline bool letter(unsigned char ch) { return std::isalpha(ch) || ch == '_' || ch >= 128; }
// Escaped keywords remain identifiers throughout declaration and call lookup.
inline bool word(View text) {
    if (text.starts_with('@')) text.remove_prefix(1);
    return !text.empty() && letter(text.front());
}
inline bool part(unsigned char ch) { return letter(ch) || std::isdigit(ch); }

struct Token {
    View text;
    Id line, column;
    Index mate = none;
};

// A generated file may produce millions of punctuation tokens. Release large
// runs directly to the OS so the binding pass need not compete with idle pages.
template<class T> struct Scratch {
    using value_type=T;
    static constexpr size_t threshold=(1u<<20)/sizeof(T);

    // Small lexer runs use the ordinary allocator.
    T* allocate(size_t n) {
        if (n<threshold) return std::allocator<T>{}.allocate(n);
        if (n>SIZE_MAX/sizeof(T)) throw std::bad_array_new_length();
        auto* memory=mmap(nullptr,n*sizeof(T),PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANON,-1,0);
        if (memory==MAP_FAILED) throw std::bad_alloc();
        return static_cast<T*>(memory);
    }

    // Vector passes its original capacity, including untouched reserved pages.
    void deallocate(T* p,size_t n) noexcept {
        if (n<threshold) std::allocator<T>{}.deallocate(p,n);
        else munmap(p,n*sizeof(T));
    }
    bool operator==(const Scratch&) const = default;
};
using Tokens=std::vector<Token,Scratch<Token>>;

// A restricted expression grammar keeps invalid directives from selecting either branch.
class Condition {
    View text;
    const Names& symbols;

    // Trim space before inspecting an operator, including the end of an expression.
    bool accept(View op) {
        while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front())))
            text.remove_prefix(1);
        if (!text.starts_with(op)) return false;
        text.remove_prefix(op.size());
        return true;
    }

    // Bound nesting independently of the source byte limit.
    bool atom(int depth) {
        if (depth > 96) throw std::invalid_argument("C# condition too deep");
        if (accept("!")) return !atom(depth+1);
        if (accept("(")) {
            auto value = expression(depth+1);
            if (!accept(")")) throw std::invalid_argument("C# condition missing ')'");
            return value;
        }
        Index i = 0;
        while (i < text.size() && part(text[i])) ++i;
        if (!i || !letter(text.front())) throw std::invalid_argument("C# condition missing operand");
        auto key = text.substr(0, i);
        text.remove_prefix(i);
        if (key == "true" || key == "false") return key == "true";
        return symbols.contains(key);
    }

    // Always parse both sides, even when the left operand determines the result.
    bool equality(int depth) {
        bool value = atom(depth);
        while (true) {
            if (accept("==")) value = value == atom(depth);
            else if (accept("!=")) value = value != atom(depth);
            else return value;
        }
    }

    // Consume the higher-precedence conjunction before any disjunction.
    bool conjunction(int depth) {
        bool value = equality(depth);
        while (accept("&&")) value &= equality(depth);
        return value;
    }

    // Return the value of one disjunction up to a closing parenthesis or end.
    bool expression(int depth) {
        bool value = conjunction(depth);
        while (accept("||")) value |= conjunction(depth);
        return value;
    }

public:
    Condition(View input, const Names& defined) : text(input), symbols(defined) {}

    // Reject unsupported operators rather than guessing whether a branch is active.
    bool evaluate() {
        bool result = expression(0);
        if (!accept("//") && !text.empty()) throw std::invalid_argument("invalid C# condition");
        return result;
    }
};

// Optional, trace-only views of top-level holes keyed by the string token.
// Neither the graph token stream nor the persisted facts include the bodies.
using Interpolations=std::map<Index,std::vector<Token>>;

class Lexer {
    Interpolations* holes=nullptr;
    struct Branch { bool parent, taken, last; };
    std::vector<Branch> branches;
    Names symbols;
    bool active = true;
    View text;
    Index pos = 0;
    Id line = 1, column = 1;
    Tokens tokens;
    std::vector<Index> stack;

    char ch(Index ahead = 0) const { return pos + ahead < text.size() ? text[pos+ahead] : 0; }

    // C# recognizes NEXT LINE, LINE SEPARATOR and PARAGRAPH SEPARATOR
    // in addition to CR and LF, including in directives and comments.
    Index unicode_break() const {
        if (ch()=='\xc2' && ch(1)=='\x85') return 2;
        if (ch()=='\xe2' && ch(1)=='\x80' && (ch(2)=='\xa8' || ch(2)=='\xa9')) return 3;
        return 0;
    }

    // The host has already validated UTF-8. Supplementary scalars occupy two UTF-16 units.
    void advance() {
        if (auto width=unicode_break()) {
            pos+=width;
            ++line;
            column=1;
            return;
        }
        unsigned char c = text[pos++];
        if (c == '\n' || c == '\r') {
            if (c == '\r' && ch() == '\n') ++pos;
            ++line;
            column = 1;
        } else if ((c & 0xc0) != 0x80) {
            column += c >= 0xf0 ? 2 : 1;
        }
    }

    // Leave the newline for advance() to consume, including the CRLF case.
    View rest_of_line() {
        Index start = pos;
        while (pos < text.size() && ch() != '\r' && ch() != '\n' && !unicode_break()) advance();
        return text.substr(start, pos-start);
    }

    // Generated sources may contain typeof(##NAME##) before substitution.
    // Keep the marker opaque so its name cannot become a type or a call.
    void type_placeholder() {
        Token marker{text.substr(pos,1),line,column};
        advance();
        advance();
        if (!letter(ch()) || unicode_break()) throw std::invalid_argument("invalid C# type placeholder");
        while (part(ch()) && !unicode_break()) advance();
        if (ch()!='#' || ch(1)!='#') throw std::invalid_argument("incomplete C# type placeholder");
        advance();
        advance();
        while (std::isspace(static_cast<unsigned char>(ch())) || unicode_break()) advance();
        if (ch()!=')') throw std::invalid_argument("unexpected tokens after C# type placeholder");
        emit(marker);
    }

    // Per-file symbols must never affect another compilation unit.
    void directive() {
        advance();
        while (ch() == ' ' || ch() == '\t') advance();
        Index start = pos;
        while (part(ch()) && !unicode_break()) advance();
        View key = text.substr(start, pos-start);
        View arg = rest_of_line();
        if (key == "if") {
            branches.push_back({active, false, false});
            active = active && Condition(arg, symbols).evaluate();
            branches.back().taken = active;
        } else if (key == "elif" || key == "else" || key == "endif") {
            if (branches.empty()) throw std::invalid_argument("unmatched C# branch");
            auto& branch = branches.back();
            if (key == "endif") {
                active = branch.parent;
                branches.pop_back();
                return;
            }
            if (branch.last) throw std::invalid_argument("unexpected C# branch after else");
            branch.last = key == "else";
            active = branch.parent && !branch.taken && (branch.last || Condition(arg, symbols).evaluate());
            branch.taken |= active;
        } else if (active && (key == "define" || key == "undef")) {
            while (!arg.empty() && (arg.front() == ' ' || arg.front() == '\t')) arg.remove_prefix(1);
            Index end = 0;
            while (end < arg.size() && part(arg[end])) ++end;
            if (!end || !letter(arg.front())) throw std::invalid_argument("invalid C# directive symbol");
            if (key == "define") symbols.insert(arg.substr(0, end));
            else symbols.erase(arg.substr(0, end));
        }
    }

    // Consume a complete interpolation expression opaquely. Nested string
    // literals and comments must never become apparent calls or signature names.
    void interpolation(Index depth) {
        if (depth>64) throw std::invalid_argument("deep C# interpolation");
        Index level=1;
        while (pos<text.size()) {
            if (ch()=='/' && ch(1)=='/') { rest_of_line(); continue; }
            if (ch()=='/' && ch(1)=='*') { block_comment(); continue; }
            bool verbatim=false;
            Index dollars=prefix(verbatim);
            if (pos==text.size()) break;
            if (ch()=='"' || ch()=='\'') {
                quoted(ch(),verbatim,dollars,depth);
                continue;
            }
            char c=ch();
            advance();
            if (c=='{') ++level;
            if (c=='}' && --level==0) return;
        }
        throw std::invalid_argument("incomplete C# interpolation");
    }

    // Verbatim interpolation permits both prefix orders. In a raw string,
    // the dollar count tells how many consecutive braces start a field.
    Index prefix(bool& verbatim) {
        Index dollars=0;
        while (ch()=='@' || ch()=='$') {
            if (ch()=='@') verbatim=true;
            else ++dollars;
            advance();
        }
        return dollars;
    }

    // Ignore comments in ordinary source and in nested interpolations alike.
    void block_comment() {
        advance();
        advance();
        while (pos<text.size() && !(ch()=='*' && ch(1)=='/')) advance();
        if (pos==text.size()) throw std::invalid_argument("unterminated C# comment");
        advance();
        advance();
    }

    // Treat quoted text as opaque, including raw and verbatim strings.
    void quoted(char quote, bool verbatim, Index dollars, Index depth=0) {
        advance();
        Index width = 1;
        if (quote == '"' && !verbatim && ch() == '"' && ch(1) == '"') {
            while (ch() == '"') { advance(); ++width; }
        }
        while (pos < text.size()) {
            if (dollars && ch()=='{') {
                Index braces=0;
                while (ch()=='{') { advance(); ++braces; }
                // Ordinary strings escape braces by doubling them.
                bool opens=width>1 ? braces>=dollars : braces%2==1;
                if (opens) {
                    auto begin=pos;
                    Token field{{},line,column};
                    interpolation(depth+1);
                    if (holes && !depth) {
                        field.text=text.substr(begin,pos-begin-1);
                        (*holes)[tokens.size()].push_back(field);
                    }
                }
                continue;
            }
            if (width > 1) {
                Index count = 0;
                while (ch() == quote) { advance(); ++count; }
                if (count >= width) return;
                if (count) continue;
            } else if (ch() == quote) {
                advance();
                if (!verbatim || ch() != quote) return;
            } else if (ch() == '\\' && !verbatim) {
                advance();
                if (pos == text.size()) break;
            } else if (!verbatim && (ch() == '\n' || ch() == '\r')) {
                break;
            }
            advance();
        }
        throw std::invalid_argument("unterminated C# literal");
    }

    // Record balanced spans once for skipping argument lists and nested declarations.
    void emit(Token token) {
        View match;
        if (token.text == "(" || token.text == "{" || token.text == "[")
            stack.push_back(tokens.size());
        else if (token.text == ")") match = "(";
        else if (token.text == "}") match = "{";
        else if (token.text == "]") match = "[";
        if (!match.empty()) {
            if (stack.empty() || tokens[stack.back()].text != match)
                throw std::invalid_argument("unbalanced C# delimiter");
            token.mate = stack.back();
            tokens[token.mate].mate = tokens.size();
            stack.pop_back();
        }
        tokens.push_back(token);
    }

    // Preserve only the category used by infer(). Even if malformed input puts
    // literals into type or namespace positions, facts cannot carry their bodies.
    static View symbolic(View token) {
        if (token.front()=='"' || token.front()=='\'') return token.substr(0,1);
        if (!std::isdigit(static_cast<unsigned char>(token.front()))) return token;
        switch (std::tolower(static_cast<unsigned char>(token.back()))) {
            case 'm': return "0m";
            case 'f': return "0f";
            case 'l': return "0l";
            case 'd': return "0d";
            default: return token.find('.')==none ? "0" : "0.0";
        }
    }

    // Unify @name with name for ordinary identifiers. A reserved keyword
    // cannot legally refer to an identifier without its escape.
    static bool reserved(View name) {
        static const Names keywords{
            "abstract","as","base","bool","break","byte","case","catch","char","checked",
            "class","const","continue","decimal","default","delegate","do","double","else",
            "enum","event","explicit","extern","false","finally","fixed","float","for","foreach",
            "goto","if","implicit","in","int","interface","internal","is","lock","long","namespace",
            "new","null","object","operator","out","override","params","private","protected","public",
            "readonly","ref","return","sbyte","sealed","short","sizeof","stackalloc","static","string",
            "struct","switch","this","throw","true","try","typeof","uint","ulong","unchecked","unsafe",
            "ushort","using","virtual","void","volatile","while"};
        return keywords.contains(name);
    }

    // Keep the physical column at the start of the prefix for diagnostic sites.
    void next(bool retainSpans) {
        Token token{{}, line, column};
        bool verbatim = false;
        Index dollars=prefix(verbatim);
        if (pos == text.size() || unicode_break()) return;
        Index start = pos;
        if (ch() == '"' || ch() == '\'') {
            quoted(ch(), verbatim, dollars);
        } else if (part(ch())) {
            bool number = std::isdigit(static_cast<unsigned char>(ch()));
            while (part(ch()) && !unicode_break()) advance();
            if (number && ch() == '.' && std::isdigit(static_cast<unsigned char>(ch(1)))) {
                advance();
                while (part(ch()) && !unicode_break()) advance();
            }
        } else {
            if (ch() == '=' && ch(1) == '>') advance();
            advance();
        }
        token.text = text.substr(start, pos-start);
        if (verbatim && !dollars && reserved(token.text))
            token.text = text.substr(start-1, pos-start+1);
        if (!retainSpans) token.text = symbolic(token.text);
        emit(token);
    }

public:
    // A validated active body can begin at a nonzero UTF-16 offset.
    Lexer(View source, const std::vector<std::string>& defines,Id row=1,Id col=1)
        : symbols(defines.begin(), defines.end()), text(source), line(row), column(col) {}

    // Numeric categories such as "0m" live outside the source buffer. Resolve
    // them only after the token cache has saved offsets into the current file.
    static void normalize(Tokens& raw) {
        for (auto& token:raw) token.text=symbolic(token.text);
    }

    // Inactive code may contain unbalanced syntax and must be skipped before tokenization.
    Tokens run(bool retainSpans=false,Interpolations* fields=nullptr) {
        holes=fields;
        // Every token consumes at least one byte. Reserve only virtual space
        // for large inputs, avoiding simultaneous old and new token arrays.
        if (text.size()>=(256u<<10)) tokens.reserve(text.size());
        while (pos < text.size()) {
            if (std::isspace(static_cast<unsigned char>(ch())) || unicode_break()) advance();
            else if (ch() == '#') {
                if (active && ch(1)=='#' && tokens.size()>=2 && tokens.back().text=="(" &&
                    tokens[tokens.size()-2].text=="typeof") type_placeholder();
                else directive();
            }
            else if (!active || (ch() == '/' && ch(1) == '/')) rest_of_line();
            else if (ch() == '/' && ch(1) == '*') block_comment();
            else next(retainSpans);
        }
        if (!stack.empty() || !branches.empty()) throw std::invalid_argument("incomplete C# source");
        return std::move(tokens);
    }
};
}
