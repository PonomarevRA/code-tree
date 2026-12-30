#pragma once
#include "native_diagnostic.hpp"
#include "symbols.hpp"
#include <algorithm>

namespace ct::infer {
using namespace symbols;

// Keep spelling views only during this pass. A literal counts as a single
// argument but its text is never exposed to the recognizers or fact writer.
struct Token {
    View text;
    Pos pos;
    Id mate=missing;
    bool word=false,caseBody=false,arm=false;
};

inline bool letter(unsigned char c) {
    return c=='_' || c=='$' || (c>='a' && c<='z') || (c>='A' && c<='Z') || c>=128;
}
inline bool digit(char c) { return c>='0' && c<='9'; }

class Lexer {
    View text;
    size_t offset=0;
    Pos p{1,1};
    std::vector<Token> tokens;
    std::vector<Id> stack;
    Id type_line=0,clauseEndLine=0;
    bool hashTuples=false;
    bool clause=false,receiverDeclaration=false,division=false;

    char peek(size_t n=0) const { return n<text.size()-offset ? text[offset+n] : 0; }
    bool starts(View marker) const { return text.substr(offset).starts_with(marker); }

    // The graph counts UTF-16 columns even in skipped comments and strings.
    void step() {
        if (offset==text.size()) throw Invalid{};
        unsigned char c=text[offset++];
        if (c=='\n' || c=='\r') {
            if (c=='\r' && peek()=='\n') ++offset;
            ++p.line;
            p.column=1;
        } else if ((c&192)!=128) p.column+=1+(c>=240);
    }
    void skip(size_t n) { while (n--) step(); }
    void line() {
        while (peek() && peek()!='\n' && peek()!='\r') step();
    }
    void block(View open,View close) {
        skip(open.size());
        size_t depth=1;
        while (depth) {
            if (starts(close)) { skip(close.size()); --depth; }
            else if (starts(open)) { skip(open.size()); ++depth; }
            else step();
        }
    }
    void literal() {
        auto start=p;
        char c=peek();
        size_t width=(c==peek(1) && c==peek(2)) ? 3 : 1;
        auto marker=text.substr(offset,width);
        skip(width);
        while (!starts(marker)) {
            if (!peek()) throw SourceFailure("UNTERMINATED_LITERAL",start.line,start.column);
            if (peek()=='\\' && c!='`') step();
            step();
        }
        skip(width);
    }

    // Long bracket literals close only at a delimiter of the same width.
    // Preserve ordinary [[...]] expressions, which can be nested lists.
    // A literal needs a marked separator. Comments can use a bare one.
    bool long_bracket(bool comment) {
        const size_t begin=comment?2:0;
        if (peek(begin)!='[') return false;
        size_t end=begin+1;
        while (peek(end)=='=') ++end;
        if (peek(end)!='[') return false;
        if (!comment && end==1) return false;
        auto start=p;
        skip(end+1);
        while (offset<text.size()) {
            if (peek()!=']') { step(); continue; }
            size_t close=1;
            while (peek(close)=='=') ++close;
            if (close==end-begin && peek(close)==']') {
                skip(close+1);
                if (!comment) push({{},start});
                return true;
            }
            skip(close);
        }
        throw Invalid{};
    }

    // Look only at the expression before this brace. Jump over balanced
    // arguments so that a case nested inside a call cannot own this block.
    bool case_body(Id end) const {
        for (Id i=end,steps=0;i && steps<24;++steps) {
            const auto& t=tokens[--i];
            if (t.text=="case" || t.text=="match") return i+1<end;
            if (t.text==")" || t.text=="]") i=t.mate;
            else if (!t.word && !t.text.empty() && !digit(t.text.front()) &&
                     t.text!="." && t.text!="," && t.text!="==" && t.text!="!=" &&
                     t.text!="<" && t.text!=">" && t.text!="<=" && t.text!=">=") break;
        }
        return false;
    }

    // Only the first separated arrow of an arm distinguishes a pattern
    // from its result. A subsequent pointer access remains qualified.
    bool case_arrow(const Token& arrow) const {
        if (stack.empty() || !tokens[stack.back()].caseBody ||
            tokens.back().pos.line!=arrow.pos.line || !space(arrow.text.data()[-1])) return false;
        for (size_t j=tokens.size(),steps=0;j>stack.back()+1 && steps<48;++steps) {
            const auto& prev=tokens[--j];
            if (prev.pos.line!=arrow.pos.line) return !prev.arm;
            if (prev.arm) return false;
            if (prev.mate<j) j=prev.mate;
        }
        return true;
    }

    // Pair delimiters once. Later passes can skip nested arguments in O(1).
    void push(Token token) {
        if (tokens.size()>=1024u*1024) throw Invalid{};
        Id i=Id(tokens.size());
        auto s=token.text;
        if (s=="{") token.caseBody=case_body(i);
        if (s=="->") token.arm=case_arrow(token);
        if (s=="{" || s=="(" || s=="[") stack.push_back(i);
        if (s=="}" || s==")" || s=="]") {
            if (stack.empty()) throw Invalid{};
            token.mate=stack.back();
            stack.pop_back();
            auto& first=tokens[token.mate];
            if ((s=="}" && first.text!="{") || (s==")" && first.text!="(") ||
                (s=="]" && first.text!="[")) throw Invalid{};
            first.mate=i;
        }
        tokens.push_back(token);
    }

    // A rule head starts a line and is followed by ":-". Only inside
    // that proven shape can // be an arithmetic operator instead of a
    // comment. Keep % comments opaque even after a goal on the same line.
    bool clause_head() const {
        if (!stack.empty() || tokens.empty() || tokens.back().text!=")") return false;
        auto open=tokens.back().mate;
        if (!open || !tokens[open-1].word) return false;
        return open==1 || tokens[open-2].pos.line<tokens[open-1].pos.line;
    }

    // Do not reinterpret ordinary hash comments. A function type or
    // declaration returning a tuple provides evidence for later patterns.
    bool tuple_marker() {
        if (!starts("#(")) return false;
        if (hashTuples) return true;
        auto n=tokens.size();
        if (n<4 || tokens[n-1].text!="->" || tokens[n-2].text!=")") return false;
        auto open=tokens[n-2].mate;
        if (!open) return false;
        if (tokens[open-1].text!="fn" &&
            !(open>=2 && tokens[open-1].word && tokens[open-2].text=="fn")) return false;
        hashTuples=true;
        return true;
    }

    // At a line boundary "(*" normally opens a nested comment. Only a
    // complete dereference followed by a member inside a brace can override it.
    bool pointer_member() const {
        if (!letter(peek(2))) return false;
        // Nested conditionals may surround the member expression.
        size_t depth=stack.size();
        while (depth && tokens[stack[depth-1]].text!="{") {
            if (stack.size()-depth>=16) return false;
            --depth;
        }
        if (!depth) return false;
        size_t end=3;
        while (end-2<1024 && (letter(peek(end)) || digit(peek(end)))) ++end;
        return peek(end)==')' && peek(end+1)=='-' && peek(end+2)=='>' && letter(peek(end+3));
    }

    void token() {
        auto c=peek();
        if (space(c)) { step(); return; }
        bool head=tokens.empty() || tokens.back().pos.line<p.line;
        // A percent literal may contain unmatched punctuation. Accept it
        // only after an expression introducer, preserving modulo and indices.
        if (starts("%[") && !tokens.empty() &&
            (tokens.back().text=="=" || tokens.back().text=="<" || tokens.back().text=="(" ||
             tokens.back().text=="," || tokens.back().text=="return")) {
            auto start=p;
            skip(2);
            size_t level=1;
            while (level) {
                if (peek()=='\\') step();
                else if (peek()=='[') ++level;
                else if (peek()==']') --level;
                step();
            }
            push({{},start});
            return;
        }
        if (starts("/+")) { block("/+","+/"); return; }
        if (starts("/*")) { block("/*","*/"); return; }
        // In a prefix form, (* a b) can be a multiplication.
        bool prefix=tokens.size()>1 && tokens[0].text=="(" && tokens[1].word;
        if (starts("(*") && !prefix && ((head && !pointer_member()) ||
            (offset && space(text[offset-1]) && space(peek(2))))) {
            block("(*","*)");
            return;
        }
        if (starts("{-") && !digit(peek(2))) { block("{-","-}"); return; }
        if (starts("##[")) { block("##[","]##"); return; }
        if (starts("#[") && space(peek(2))) { block("#[","]#"); return; }
        if ((c=='[' && long_bracket(false)) || (starts("--[") && long_bracket(true))) return;
        // A line-initial doubled backslash introduces literal text in
        // block strings. Delimiters there must not unbalance the file.
        if (head && starts("\\\\")) {
            auto start=p;
            line();
            push({{},start});
            return;
        }
        if (starts(":-") && clause_head()) {
            push({text.substr(offset,2),p});
            skip(2);
            clause=true;
            return;
        }
        if (clause && c=='.' && (space(peek(1)) || !peek(1) || peek(1)=='%')) {
            clause=false;
            clauseEndLine=p.line;
        }
        if ((clause || clauseEndLine==p.line) && c=='%') { line(); return; }
        // Require two independent cues before interpreting the ambiguous
        // infix // as division. A full comment line always stays opaque.
        if (!head && receiverDeclaration && starts("//=")) division=true;
        if ((!clause && (head || !division) && starts("//")) || (c=='#' && !tuple_marker()) || (head && (c=='%' || c==';' || (c=='!' && space(peek(1))))) ||
            (starts("--") && (head || (offset && space(text[offset-1]) && space(peek(2)))))) { line(); return; }
        auto start=offset;
        auto pos=p;
        if (c==39 && type_line==p.line && letter(peek(1))) {
            size_t width=2;
            while (letter(peek(width)) || digit(peek(width))) ++width;
            if (peek(width)!=39) {
                skip(width);
                push({{},pos});
                return;
            }
        }
        if (c=='"' || c==39 || c=='`') {
            literal();
            push({{},pos});
            return;
        }
        bool word=letter(c);
        if (word || digit(c)) {
            while (letter(peek()) || digit(peek())) step();
            // Keep a predicate or mutator suffix only immediately before
            // the argument list. An infix operator stays a separate token.
            if (word && (peek()=='?' || peek()=='!') && peek(1)=='(') step();
            // Numeric separators and explicitly suffixed constants share
            // the token on their left. They do not open a string literal.
            if (digit(c)) {
                while (peek()==39 && (digit(peek(1)) || letter(peek(1)))) {
                    step();
                    while (letter(peek()) || digit(peek())) step();
                }
            }
        } else if (starts("=>") || starts("->") || starts(":=") || starts("::") ||
                   starts("<-") || starts("==") || starts("!=") || starts("<=") || starts(">=")) skip(2);
        else step();
        auto spelling=text.substr(start,offset-start);
        if (spelling=="." && tokens.size()>=2 && tokens.back().text=="self" &&
            tokens[tokens.size()-2].text=="def") receiverDeclaration=true;
        if (head && spelling=="type") type_line=pos.line;
        if (word && spelling.size()>1024) throw Invalid{};
        push({spelling,pos,missing,word});
    }

public:
    explicit Lexer(View input):text(input) {}
    std::vector<Token> run() {
        while (offset<text.size()) token();
        if (!stack.empty()) throw Invalid{};
        return std::move(tokens);
    }
};
}
