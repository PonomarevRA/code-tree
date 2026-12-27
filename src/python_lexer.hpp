#pragma once
#include "model.hpp"
#include <span>
#include <string_view>

namespace ct::py {
using Text = std::string_view;
struct InvalidSource { Id line=0, column=0; };

// Token text borrows the immutable File. Depth counts the groups containing a token.
struct Token {
    Text text;
    Id line, column, depth;
    bool word;
};
using Tokens = std::span<const Token>;

// Python accepts Unicode identifiers. Treat each valid non-ASCII run as a name
// constituent without attempting normalization or a full Unicode XID table.
inline bool initial(unsigned char c) {
    return c == '_' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c >= 128;
}
inline bool part(unsigned char c) { return initial(c) || (c >= '0' && c <= '9'); }

// Stream one logical line at a time to keep token storage bounded by a statement.
class Lexer {
    Text source;
    size_t pos = 0;
    Id line = 1, column = 1;
    std::vector<char> groups;

    char peek(size_t ahead = 0) const {
        return ahead < source.size() - pos ? source[pos + ahead] : '\0';
    }

    // Input is UTF-8. Advance bytewise while charging only lead bytes in UTF-16 units.
    void step() {
        unsigned char c = source[pos++];
        if (c == '\r' || c == '\n') {
            if (c == '\r' && peek() == '\n') ++pos;
            ++line;
            column = 1;
        } else if ((c & 0xc0) != 0x80) {
            column += c >= 0xf0 ? 2 : 1;
        }
    }

    // Only a prefix immediately touching a quote can introduce a formatted string.
    static bool formatted(Text prefix) {
        if (prefix.size() > 2) return false;
        unsigned f = 0;
        for (char c : prefix) {
            if (c == 'f' || c == 'F') ++f;
            else if (c != 'r' && c != 'R') return false;
        }
        return f == 1;
    }

    // Tokenize only replacement expressions. Synthetic boundaries isolate separate
    // fields and keep expression punctuation inside the current string group.
    void field(std::vector<Token>& tokens) {
        if (groups.size() >= 200) throw InvalidSource{line,column};
        size_t outer = groups.size();
        groups.push_back('}');
        tokens.push_back({"#field", line, column, static_cast<Id>(outer), false});
        step();
        while (pos < source.size()) {
            char c = peek();
            if (groups.size() == outer + 1 && (c == '}' || c == ':' ||
                (c == '!' && peek(1) != '='))) {
                groups.pop_back();
                tokens.push_back({"#end", line, column, static_cast<Id>(outer), false});
                step();
                return;
            }
            if (c == '#') {
                while (pos < source.size() && peek() != '\n' && peek() != '\r') step();
            } else if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f') {
                step();
            } else {
                token(tokens);
            }
        }
        throw InvalidSource{line,column};
    }

    // Consume a quoted literal and append replacement fields to tokens when
    // interpolate is set. Unterminated strings and invalid fields raise InvalidSource.
    void literal(std::vector<Token>& tokens, bool interpolate) {
        char quote = peek();
        bool triple = peek(1) == quote && peek(2) == quote;
        step();
        if (triple) { step(); step(); }
        while (pos < source.size()) {
            if (interpolate && peek() == '{') {
                if (peek(1) == '{') { step(); step(); }
                else field(tokens);
                continue;
            }
            if (peek() == quote && (!triple || (peek(1) == quote && peek(2) == quote))) {
                step();
                if (triple) { step(); step(); }
                return;
            }
            if (!triple && (peek() == '\n' || peek() == '\r')) throw InvalidSource{line,column};
            if (peek() == '\\') {
                step();
                if (pos == source.size()) throw InvalidSource{line,column};
                // Backslashes can escape quotes, but an opening brace still
                // starts a field or a doubled literal brace in any f-string.
                if (interpolate && peek() == '{') continue;
            }
            step();
        }
        throw InvalidSource{line,column};
    }

    // Combine comparisons and assignments so a comparison cannot shadow a binding.
    void punctuation() {
        char c = peek();
        const InvalidSource position{line,column};
        step();
        if (c == '(' || c == '[' || c == '{') {
            if (groups.size() >= 200) throw position;
            groups.push_back(c == '(' ? ')' : c == '[' ? ']' : '}');
        } else if (c == ')' || c == ']' || c == '}') {
            if (groups.empty() || groups.back() != c) throw position;
            groups.pop_back();
        } else if (peek() == '=' && Text("=!<>:+-*/%@|&^").find(c) != Text::npos) {
            step();
        }
    }

    // Read one non-whitespace token with the same coordinates in code and fields.
    void token(std::vector<Token>& tokens) {
        if (tokens.size() >= 262144) throw InvalidSource{line,column};
        auto start = pos;
        char c = peek();
        Token t{{}, line, column, static_cast<Id>(groups.size()), initial(c)};
        if (part(c)) while (part(peek())) step();
        if ((peek() == '"' || peek() == '\'') &&
            (start == pos || formatted(source.substr(start, pos - start)))) {
            literal(tokens, start != pos);
            t.word = false;
        } else if (start == pos) {
            punctuation();
            if (c == ')' || c == ']' || c == '}') --t.depth;
        }
        t.text = source.substr(start, pos - start);
        tokens.push_back(t);
    }

public:
    explicit Lexer(Text input) : source(input) {
        if (source.find('\0') != Text::npos) throw InvalidSource{};
    }

    // Skip blank lines, comments and bracketed line breaks. Indentation uses tab stops.
    bool next(std::vector<Token>& tokens, Id& indent) {
        tokens.clear();
        indent = 0;
        while (pos < source.size()) {
            char c = peek();
            if (c == '\n' || c == '\r') {
                step();
                if (groups.empty() && !tokens.empty()) return true;
                if (tokens.empty()) indent = 0;
            } else if (c == '\\' && (peek(1) == '\n' || peek(1) == '\r')) {
                step();
                step();
            } else if (c == '#') {
                while (pos < source.size() && peek() != '\n' && peek() != '\r') step();
            } else if (c == ' ' || c == '\t' || c == '\f') {
                if (tokens.empty()) indent = c == '\t' ? (indent / 8 + 1) * 8 : indent + 1;
                step();
            } else {
                token(tokens);
            }
        }
        if (!groups.empty()) throw InvalidSource{line,column};
        return !tokens.empty();
    }
};
}
