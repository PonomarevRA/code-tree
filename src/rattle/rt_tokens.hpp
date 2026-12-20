#pragma once
#include "documents.hpp"

// Keep AnTT text in its own lexical mode. Its comment delimiters and names
// differ from Rattle, even inside the same function signature.
namespace ct::documents::rt {
// Rattle identifiers include non-ASCII text. Keep UTF-8 byte sequences together.
inline bool initial(unsigned char c) {
    return c=='_' || (c>='A' && c<='Z') || (c>='a' && c<='z') || c>=128;
}
inline bool digit(char c) { return c>='0' && c<='9'; }
inline bool identifier(View s) { return !s.empty() && initial(s.front()); }

// Additional clause words come from compiler/syntax/src/parser/types.rt.
inline bool clause(View s) {
    return s=="requires" || s=="ensures" || s=="always" || s=="canceled" ||
           s=="panics_only_if" || s=="spec" || s=="total_if";
}

class Tokens {
    struct Token { Id start,end,next; bool antt; };
    std::vector<Token> tokens;

    // Recognize a clause backwards from its opening brace. A caller can use
    // the same marker to skip a named or starred clause in constant time.
    bool starts_antt(size_t i) const {
        if (!i) return false;
        if (at(i-1)=="ghost" || (at(i-1)=="!" && at(i-2)=="prove")) return true;
        if ((at(i-1)==":" || at(i-1)=="=") && at(i-3)=="ghost") return true;
        if (at(i-2)=="for" && at(i-1).starts_with('"')) return true;
        if (clause(at(i-1))) {
            auto before=at(i-2);
            return before!="mod" && before!="struct" && before!="enum" &&
                   before!="trait" && before!="impl";
        }
        if (identifier(at(i-1))) --i;
        if (at(i-1)=="*") --i;
        return clause(at(i-1));
    }

    // Consume one literal or escaped AnTT name without exposing its contents.
    size_t quoted(size_t i,View closing) const {
        while (i<text.size()) {
            if (text.substr(i).starts_with(closing)) return i+closing.size();
            if (text[i]=='\\') ++i;
            ++i;
        }
        throw Invalid{};
    }

    // A single quoted character and a lifetime share the same first byte.
    size_t character(size_t i) const {
        size_t p=i+1;
        if (p==text.size()) return p;
        if (text[p]=='\\') return quoted(p,"'");
        ++p;
        while (p<text.size() && (static_cast<unsigned char>(text[p])&192)==128) ++p;
        return p<text.size() && text[p]=='\'' ? p+1 : i+1;
    }

    // A raw literal closes only at a quote with the original hash count.
    size_t raw(size_t i) const {
        size_t p=i+1;
        while (p<text.size() && text[p]=='#') ++p;
        if (p==text.size() || text[p]!='"') return i;
        if (p-i>256) throw Invalid{};
        String delimiter="\""+String(p-i-1,'#');
        auto end=text.find(delimiter,p+1);
        if (end==View::npos) throw Invalid{};
        return end+delimiter.size();
    }

    // Skip arbitrarily nested block comments with one depth counter.
    size_t comment(size_t i,View open,View close) const {
        size_t depth=1;
        i+=2;
        while (i<text.size()) {
            auto pair=text.substr(i,2);
            if (pair==close) {
                i+=2;
                if (!--depth) return i;
            } else if (pair==open) { ++depth; i+=2; }
            else ++i;
        }
        throw Invalid{};
    }

    // Bound token storage independently of the source and graph budgets.
    void push(size_t begin,size_t end,bool antt) {
        if (tokens.size()>=(1u<<20)) throw Invalid{};
        tokens.push_back({Id(begin),Id(end),Id(tokens.size()+1),antt});
    }

    // Match groups in one pass. The outer AnTT brace and its closing token
    // delimit a non-executable region, including nested record expressions.
    void lex() {
        std::vector<size_t> stack;
        size_t antt_depth=0;
        for (size_t i=0;i<text.size();) {
            const size_t start=i;
            const auto tail=text.substr(i);
            const char c=text[i];
            bool antt=antt_depth!=0;
            if (space(c)) { ++i; continue; }
            if ((!antt && tail.starts_with("//")) ||
                (antt && tail.starts_with("--") && (!i || space(text[i-1]) ||
                    View("(){}.;,@").find(text[i-1])!=View::npos))) {
                i=text.find_first_of("\r\n",i);
                continue;
            }
            if (!antt && tail.starts_with("/*")) { i=comment(i,"/*","*/"); continue; }
            if (antt && tail.starts_with("{-")) { i=comment(i,"{-","-}"); continue; }
            if (c=='"') i=quoted(i+1,"\"");
            else if (antt && tail.starts_with("«")) i=quoted(i+2,"»");
            else if (c=='\'' && (!antt || (i && text[i-1]=='b'))) i=character(i);
            else if (!antt && (c=='r' || tail.starts_with("br") || tail.starts_with("cr"))) {
                auto r=i+(c!='r');
                i=raw(r);
                if (i==r) i=start;
            }
            if (i==start && initial(c)) {
                ++i;
                while (i<text.size() && (initial(text[i]) || digit(text[i]) ||
                       (antt && (text[i]=='-' || text[i]=='\'')))) ++i;
                if (i-start>4096) throw Invalid{};
            }
            if (i==start) {
                i+=tail.starts_with("::") || tail.starts_with("->") ? 2 : 1;
                if (c=='{' || (!antt && (c=='(' || c=='['))) {
                    if (stack.size()>=4096) throw Invalid{};
                    if (c=='{' && !antt && starts_antt(tokens.size())) {
                        antt=true;
                        antt_depth=stack.size()+1;
                    }
                    stack.push_back(tokens.size());
                } else if (c=='}' || (!antt && (c==')' || c==']'))) {
                    if (stack.empty()) throw Invalid{};
                    auto open=stack.back();
                    const auto opener=at(open);
                    if ((c=='}' && opener!="{") || (c==')' && opener!="(") ||
                        (c==']' && opener!="[")) throw Invalid{};
                    tokens[open].next=Id(tokens.size()+1);
                    if (stack.size()==antt_depth) antt_depth=0;
                    stack.pop_back();
                }
            }
            push(start,i,antt);
        }
        if (!stack.empty()) throw Invalid{};
    }

protected:
    const View text;
    // Offsets are 32-bit. Reject oversized sources before converting offsets.
    explicit Tokens(View source):text(source) {
        if (text.size()>(32u<<20)) throw Invalid{};
        lex();
    }
    size_t size() const { return tokens.size(); }
    size_t next(size_t i) const { return i<size()?tokens[i].next:size(); }
    bool ant(size_t i) const { return i<size() && tokens[i].antt; }
    View at(size_t i) const {
        if (i>=size()) return {};
        const auto& t=tokens[i];
        return text.substr(t.start,t.end-t.start);
    }
};
}
