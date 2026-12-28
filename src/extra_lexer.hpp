#pragma once
#include "model.hpp"
#include <string_view>
#include <vector>
#include <memory_resource>

namespace ct::extra {
using View=std::string_view;
using String=std::string;
using Index=size_t;
constexpr Index none=View::npos;
enum class Language { js, ts, java, go, cpp, csharp, unsupported };

// Token spans borrow a single input buffer. Literal contents are never used as
// names or signatures. Only relative module specifiers are inspected by imports.
struct Token {
    View text;
    Id line, column;
    Index mate=none;
    bool literal=false;
};

struct Invalid {};
struct Unbalanced : Invalid {};

inline bool initial(unsigned char c) {
    return (c>='a' && c<='z') || (c>='A' && c<='Z') || c=='$' || c=='_' || c>=128;
}
inline bool digit(char c) { return c>='0' && c<='9'; }

// Reject a call's argument list, a computed expression or a chain. Only
// strip matching parentheses surrounding one identifier before a selector.
// The original token index keeps UTF-16 coordinates and lexical bindings.
inline Index receiver_name(const std::vector<Token>& tokens,Index last) {
    if (last>=tokens.size()) return none;
    if (tokens[last].text!=")") return last;
    auto first=tokens[last].mate;
    if (first>=last) return none;
    if (first) {
        auto before=tokens[first-1].text;
        if (before==")" || before=="]" || before=="." || before=="?." || before==">" ||
            before=="->" || before=="::") return none;
        if (!before.empty() && initial(before.front()) && before!="return" &&
            before!="throw" && before!="await" && before!="yield" && before!="co_return" &&
            before!="go" && before!="defer") return none;
    }
    while (first<last && tokens[first].text=="(" && tokens[first].mate==last) {
        ++first;
        --last;
    }
    if (first!=last || tokens[first].literal || tokens[first].text.empty() ||
        !initial(tokens[first].text.front())) return none;
    return first;
}

// The identifier immediately before a raw quote must be an encoding
// prefix. A macro such as PREFIXR followed by a regular string is legal.
inline bool cpp_raw_prefix(View before) {
    if (!before.ends_with('R')) return false;
    auto start=before.size()-1;
    while (start && (initial(before[start-1]) || digit(before[start-1]))) --start;
    auto prefix=before.substr(start);
    return prefix=="R" || prefix=="u8R" || prefix=="uR" || prefix=="UR" || prefix=="LR";
}

class Lexer {
    static constexpr Index maxTokens=2*1024*1024;
    View source;
    Language lang;
    Index pos=0;
    Id line=1, column=1;
    std::vector<Token> tokens;
    // Usual nesting fits in the local arena. Deep input may grow on the heap,
    // and releasing the lexer releases the entire delimiter stack at once.
    alignas(Index) std::byte inlineSpace[512];
    std::pmr::monotonic_buffer_resource arena{inlineSpace,sizeof(inlineSpace)};
    std::pmr::vector<Index> stack{&arena};

    char at(size_t offset=0) const {
        return offset<source.size()-pos ? source[pos+offset] : '\0';
    }
    bool starts(View marker) const { return source.substr(pos).starts_with(marker); }

    // ECMAScript also ends a line comment at a line or paragraph separator.
    bool js_break() const {
        return (lang==Language::js || lang==Language::ts) && at()=='\xe2' &&
               at(1)=='\x80' && (at(2)=='\xa8' || at(2)=='\xa9');
    }

    // Input UTF-8 has already been checked. Count one UTF-16 unit per lead byte,
    // and a second unit for supplementary characters.
    void step() {
        if (js_break()) {
            pos+=3;
            ++line;
            column=1;
            return;
        }
        unsigned char c=source[pos++];
        if (c=='\r' || c=='\n') {
            if (c=='\r' && at()=='\n') ++pos;
            ++line;
            column=1;
        } else if ((c&192)!=128) column+=1+(c>=240);
    }
    void advance(size_t n) { while (n--) step(); }

    // After an escaped CR, an escaped LF belongs to the same terminator.
    void java_optional_lf() {
        if (!starts("\\u")) return;
        Index length=2;
        while (at(length)=='u') ++length;
        auto code=source.substr(pos+length,4);
        if (code=="000a" || code=="000A") advance(length+4);
    }

    // JLS 3.3 translates eligible Unicode escapes before recognizing //.
    // Only terminators and backslashes affect this scan. Keep source
    // coordinates on the original physical line for editor navigation.
    void java_line() {
        bool odd=false,translated=false;
        while (pos<source.size() && at()!='\r' && at()!='\n') {
            if (at()!='\\') {
                odd=translated=false;
                step();
                continue;
            }
            step();
            bool eligible=!odd || translated;
            odd=!odd;
            translated=false;
            if (!eligible || at()!='u') continue;
            do step(); while (at()=='u');
            if (starts("005c") || starts("005C")) {
                advance(4);
                translated=true;
            } else if (starts("000a") || starts("000A") || starts("000d") || starts("000D")) {
                bool cr=at(3)=='d' || at(3)=='D';
                advance(4);
                if (cr) java_optional_lf();
                return;
            }
        }
    }

    // C++ splices escaped newlines before parsing both directives and line comments.
    void skip_line(bool continued) {
        if (lang==Language::java) return java_line();
        while (pos<source.size()) {
            bool end=at()=='\r' || at()=='\n' || js_break();
            bool more=continued && pos>0 && source[pos-1]=='\\';
            step();
            if (end && !more) return;
        }
    }

    // Java text blocks, Go raw strings and ordinary quoted strings stay opaque.
    void quoted(char delimiter) {
        bool triple=lang==Language::java && starts("\"\"\"");
        bool raw=lang==Language::go && delimiter=='`';
        step();
        if (triple) advance(2);
        while (pos<source.size()) {
            if (triple && starts("\"\"\"")) { advance(3); return; }
            if (!triple && at()==delimiter) { step(); return; }
            if (!raw && at()=='\\') {
                step();
                if (pos==source.size()) break;
            }
            step();
        }
        throw Invalid{};
    }

    // A literal boundary keeps adjacent expressions separate without
    // retaining any original template text in the token stream.
    void boundary() {
        if (tokens.size()>=maxTokens) throw Invalid{};
        tokens.push_back({source.substr(pos,1),line,column,none,true});
        step();
    }

    // Use the ordinary JS lexer inside substitutions, including its handling
    // of regexes, comments, nested strings and matched braces. The braces
    // group comma expressions so they cannot change an outer call's arity.
    void js_template(unsigned depth) {
        if (depth>=80) throw Invalid{};
        boundary();
        while (pos<source.size()) {
            if (at()=='`') { boundary(); return; }
            if (starts("${")) {
                step();
                auto outer=stack.size();
                do {
                    if (pos==source.size()) throw Invalid{};
                    token(depth+1);
                } while (stack.size()>outer);
                continue;
            }
            if (at()=='\\') {
                step();
                if (pos==source.size()) break;
            }
            step();
        }
        throw Invalid{};
    }

    // Block comments may contain quotes or braces belonging to no real scope.
    void skip_comment() {
        advance(2);
        while (pos<source.size() && !starts("*/")) step();
        if (pos==source.size()) throw Invalid{};
        advance(2);
    }

    // C++ raw literals allow inner quotes and braces with a custom terminator.
    void raw_cpp() {
        step();
        Index start=pos;
        while (pos<source.size() && at()!='(' && pos-start<=16) {
            // CRLF would invalidate the byte-counted terminator walk.
            if ((unsigned char)at()<=32 || at()==')' || at()=='\\') throw Invalid{};
            step();
        }
        if (at()!='(' || pos-start>16) throw Invalid{};
        String close=")"+String(source.substr(start,pos-start))+"\"";
        step();
        while (pos<source.size() && !starts(close)) step();
        if (pos==source.size()) throw Invalid{};
        advance(close.size());
    }

    // In a lexical C/C++ scan a directive extends past every block comment,
    // including its embedded newlines. Literal text cannot open a comment.
    void skip_directive() {
        char quote=0;
        while (pos<source.size()) {
            char c=at();
            if (c=='\\' && (at(1)=='\r' || at(1)=='\n')) {
                advance(2);
                continue;
            }
            if (c=='\r' || c=='\n') return;
            if (quote) {
                if (c=='\\' && at(1)) step();
                else if (c==quote) quote=0;
            } else if (starts("//")) {
                skip_line(true);
                return;
            } else if (starts("/*")) {
                skip_comment();
                continue;
            } else if (c=='"' && cpp_raw_prefix(source.substr(0,pos))) {
                raw_cpp();
                continue;
            } else if (c=='"' || (c=='\'' && !(pos && digit(source[pos-1]) && digit(at(1))))) {
                quote=c;
            }
            step();
        }
    }

    // A member named "if" or "return" has no control-flow meaning.
    bool property(Index name) const {
        return name && (tokens[name-1].text=="." || tokens[name-1].text=="?.");
    }

    // A statement may follow a control block, whereas an object literal is
    // an operand. Check the token before the matching opening brace.
    bool statement_block(Index open) const {
        if (open==none) return false;
        if (!open) return true;
        View before=tokens[open-1].text;
        if (before!=")") return before=="{" || before=="}" || before==";" || before=="else" ||
                                before=="do" || before=="try" || before=="catch" || before=="finally";
        Index params=tokens[open-1].mate;
        if (!params || params==none) return false;
        View head=tokens[params-1].text;
        if (head=="if" || head=="while" || head=="for" || head=="with" ||
            head=="switch" || head=="catch") return true;
        return params>=2 && tokens[params-2].text=="function" &&
               (params==2 || tokens[params-3].text!="=");
    }

    // Avoid consuming the closing tag of a JSX element as a regex.
    bool closing_tag() const {
        if (!pos || source[pos-1]!='<') return false;
        Index i=1;
        while (initial(at(i)) || digit(at(i)) || at(i)=='.' || at(i)=='-') ++i;
        return at(i)=='>';
    }

    // Skip regex literals in expression-start positions, leaving division alone.
    bool regex_start() const {
        if (lang!=Language::js && lang!=Language::ts) return false;
        if (tokens.empty()) return true;
        View v=tokens.back().text;
        if (v==")") {
            // After a control header a new statement can start. After a call
            // or grouped operand the same slash normally denotes division.
            Index open=tokens.back().mate;
            if (open==none || open==0 || property(open-1)) return false;
            View keyword=tokens[open-1].text;
            return keyword=="if" || keyword=="while" || keyword=="for" || keyword=="with";
        }
        if (v=="}") return statement_block(tokens.back().mate);
        if (v=="<" && closing_tag()) return false;
        if (v.size()==1 && View("=(,:[!?;{|&~^%*+-<>/").find(v.front())!=none) return true;
        if (property(tokens.size()-1)) return false;
        return v=="=>" || v=="return" || v=="throw" || v=="case" || v=="else" ||
               v=="do" || v=="yield" || v=="await" || v=="typeof" || v=="void";
    }
    void regex() {
        step();
        bool group=false;
        while (pos<source.size() && at()!='\n' && at()!='\r') {
            if (at()=='/' && !group) { step(); return; }
            if (at()=='[') group=true;
            if (at()==']') group=false;
            if (at()=='\\') {
                step();
                if (pos==source.size()) break;
            }
            step();
        }
        throw Invalid{};
    }

    // Pair delimiters eagerly. A broken pair makes subsequent scope ownership unsafe.
    bool pair(char c) {
        if (c=='(' || c=='{' || c=='[') {
            stack.push_back(tokens.size()-1);
            return true;
        }
        if (c!=')' && c!='}' && c!=']') return true;
        if (stack.empty()) return false;
        auto index=stack.back();
        stack.pop_back();
        char open=tokens[index].text.front();
        if ((open=='(' && c!=')') || (open=='{' && c!='}') || (open=='[' && c!=']'))
            return false;
        tokens[index].mate=tokens.size()-1;
        tokens.back().mate=index;
        return true;
    }

    // Read a single token. Comments and preprocessor directives emit nothing.
    void token(unsigned depth=0,bool* broken=nullptr) {
        char c=at();
        if (c=='`' && (lang==Language::js || lang==Language::ts)) {
            js_template(depth);
            return;
        }
        if ((unsigned char)c<=32 || js_break()) { step(); return; }
        if (lang==Language::cpp && c=='#') { skip_directive(); return; }
        // Translation-phase line splicing can form a comment delimiter. Fail
        // closed rather than tokenize the hidden payload as code.
        if (lang==Language::cpp && c=='/' && at(1)=='\\' && (at(2)=='\n' || at(2)=='\r'))
            throw Invalid{};
        if (starts("//")) { skip_line(lang==Language::cpp); return; }
        if (starts("/*")) { skip_comment(); return; }
        Index start=pos;
        Token t{{},line,column};
        if (c=='/' && regex_start()) {
            regex();
            t.literal=true;
        } else if (c=='"' || c=='\'' || c=='`') {
            if (lang==Language::cpp && c=='"' && cpp_raw_prefix(source.substr(0,start))) raw_cpp();
            else quoted(c);
            t.literal=true;
        } else if (initial(c) || digit(c)) {
            while ((initial(at()) && !js_break()) || digit(at()) ||
                   (lang==Language::cpp && digit(c) && at()=='\'' && digit(at(1)))) step();
        } else if ((lang==Language::js || lang==Language::ts) && (starts("++") || starts("--"))) {
            // Keep a postfix increment or decrement distinct from a binary operator.
            advance(2);
        } else if (starts("...")) advance(3);
        else if (starts("::") || starts("=>") || starts("->") || starts(":=") || starts("?."))
            advance(2);
        else step();
        if (tokens.size()>=maxTokens) throw Invalid{};
        t.text=source.substr(start,pos-start);
        tokens.push_back(t);
        if (!t.literal && !pair(c)) {
            if (!broken) throw Unbalanced{};
            *broken=true;
        }
    }
public:
    // An isolated balanced body can start partway through a UTF-16 line.
    Lexer(View input,Language kind,Id row=1,Id col=1):source(input),lang(kind),line(row),column(col) {}

    // Retry an unbalanced C-family file at top-level declaration boundaries.
    // Count braces independently so a mismatched parenthesis cannot turn the
    // remainder of a function into top-level code. Lexical failures still abort.
    std::vector<Token> recover_cpp_declarations() {
        if (lang!=Language::cpp) throw Invalid{};
        Index checkpoint=0,braces=0,scanned=0;
        bool broken=false;
        while (pos<source.size()) {
            auto before=tokens.size();
            token(0,&broken);
            if (before==tokens.size()) continue;
            // Discarding a damaged span must not replenish the token budget.
            if (++scanned>maxTokens) throw Invalid{};
            if (tokens.back().literal) continue;
            auto text=tokens.back().text;
            if (text=="{") ++braces;
            if (text=="}" && braces) --braces;
            if (braces) continue;

            // Keep the enclosing Objective-C type if its first method fails.
            if ((text=="-" || text=="+") && stack.empty() && !broken) checkpoint=before;
            if (text!="}" && text!=";") continue;
            if (broken || !stack.empty()) {
                tokens.resize(checkpoint);
                stack.clear();
                broken=false;
            } else checkpoint=tokens.size();
        }
        if (broken || !stack.empty()) tokens.resize(checkpoint);
        return std::move(tokens);
    }

    // The returned token vector never outlives the input file.
    std::vector<Token> run() {
        while (pos<source.size()) token();
        if (!stack.empty()) throw Unbalanced{};
        return std::move(tokens);
    }
};
}
