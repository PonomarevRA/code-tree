#pragma once
#include "documents.hpp"
#include <algorithm>

namespace ct::documents::production {
struct Token {
    View text;
    Pos pos{};
    bool identifier() const {
        if (text.empty()) return false;
        auto c=text.front();
        return word(c) && c!='-' && !(c>='0' && c<='9');
    }
    bool upper() const { return !text.empty() && text[0]>='A' && text[0]<='Z'; }
};

// Only grammar syntax is visible to the reader. Host-language actions,
// lexer sets, argument lists and string literals are opaque.
class Lexer {
    View source;
    Lines lines;
    size_t i=0;
    bool antlr;

    void until(View close) {
        auto end=source.find(close,i);
        if (end==View::npos) throw Invalid{};
        i=end+close.size();
    }

    // Escaped quotes and set terminators cannot finish a literal.
    void quoted(char end) {
        while (i<source.size()) {
            char c=source[i++];
            if (c==end) return;
            if (c=='\\' && i<source.size()) ++i;
        }
        throw Invalid{};
    }

    // Ignore comment contents also inside actions with nested braces.
    bool comment() {
        if (source.substr(i,2)=="//") {
            i=std::min(source.find('\n',i+2),source.size());
            return true;
        }
        if (source.substr(i,2)!="/*") return false;
        i+=2;
        until("*/");
        return true;
    }

    void action() {
        size_t depth=1;
        while (i<source.size()) {
            if (comment()) continue;
            char c=source[i++];
            if (c=='\'' || c=='"') quoted(c);
            else if (c=='{') ++depth;
            else if (c=='}' && !--depth) return;
        }
        throw Invalid{};
    }

    // Bison admits dots and dashes in identifiers, ANTLR reserves them.
    bool continuation(char c) const {
        return (word(c) && c!='-') || (!antlr && (c=='.' || c=='-'));
    }
public:
    Lexer(View input,bool mode):source(input),lines(input),antlr(mode) {}

    // Retain option blocks for tokenVocab and named tokens, but skip host
    // language code and stop before the Bison epilogue.
    std::vector<Token> scan(bool keepLiterals=false) {
        std::vector<Token> tokens;
        bool section=false;
        while (i<source.size()) {
            if (space(source[i])) { ++i; continue; }
            if (comment()) continue;
            auto start=i;
            char c=source[i++];
            auto previous=tokens.empty()?View{}:tokens.back().text;
            if (c=='\'' || c=='"') {
                quoted(c);
                if (!keepLiterals && (antlr || c!='"')) continue;
            }
            if (c=='[') { quoted(']'); continue; }
            if (c=='{' && !(antlr && (previous=="options" || previous=="tokens" || previous=="channels"))) {
                action();
                continue;
            }
            if (!antlr && c=='%' && i<source.size() && source[i]=='{') {
                ++i;
                until("%}");
                continue;
            }
            auto pair=source.substr(start,2);
            if (!antlr && pair=="%%") {
                if (section) break;
                section=true;
                ++i;
            } else if (pair=="->" || pair=="+=" || pair=="::") ++i;
            else if (continuation(c) || (!antlr && c=='%')) {
                while (i<source.size() && continuation(source[i])) ++i;
            }
            auto span=source.substr(start,i-start);
            if (span.starts_with('"') && span.size()>1024) continue;
            if (span.size()>1024 || tokens.size()>=524288) throw Invalid{};
            tokens.push_back({span,lines.location(span)});
        }
        return tokens;
    }
};
}
