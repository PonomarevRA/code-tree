#pragma once
#include <charconv>
#include <cstdint>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace ct::pp {
using View=std::string_view;
using String=std::string;
struct Macro {
    String body,alias;
    bool function=false;
    bool unary_constant=false;
    bool declared=false;
    bool identity=false;
    bool uncertain=false;
};
using Macros=std::map<String,Macro,std::less<>>;

[[noreturn]] inline void invalid() {
    throw std::invalid_argument("malformed or unsupported C preprocessor input");
}
inline bool space(char c) { return c==' ' || c=='\t' || c=='\v' || c=='\f'; }
inline bool letter(unsigned char c) {
    return (c>='a' && c<='z') || (c>='A' && c<='Z') || c=='_' || c>=128;
}
inline bool digit(char c) { return c>='0' && c<='9'; }
inline bool part(char c) { return letter(c) || digit(c); }
inline View trim(View s) {
    while (!s.empty() && space(s.front())) s.remove_prefix(1);
    while (!s.empty() && space(s.back())) s.remove_suffix(1);
    return s;
}

// Advance past whitespace and one identifier. Never inspect the input filesystem.
inline View identifier(View& s) {
    while (!s.empty() && space(s.front())) s.remove_prefix(1);
    if (s.empty() || !letter(s.front())) return {};
    size_t n=1;
    while (n<s.size() && part(s[n])) ++n;
    if (n>1024) invalid();
    auto name=s.substr(0,n);
    s.remove_prefix(n);
    return name;
}

// Account for repeated expressions and expansion chains across a complete file.
inline void charge(size_t& budget,size_t bytes) {
    if (bytes>budget) invalid();
    budget-=bytes;
}

// Consume a balanced opaque invocation. Its contents can include commas,
// nested invocations or quoted paths. No argument is executed or loaded.
inline bool arguments(View& input) {
    if (!input.starts_with('(')) invalid();
    unsigned depth=1;
    bool unary=true;
    char quote=0;
    for (size_t i=1;i<input.size();++i) {
        char c=input[i];
        if (quote) {
            if (c=='\\') ++i;
            else if (c==quote) quote=0;
        } else if (c=='\'' || c=='"') quote=c;
        else if (c==',' && depth==1) unary=false;
        else if (c=='(') {
            if (++depth>96) invalid();
        } else if (c==')') {
            --depth;
            if (!depth) {
                input.remove_prefix(i+1);
                return unary;
            }
        }
    }
    invalid();
}

enum class Choice { off,on,unknown };

// Expand object-like macros as tokens, preserving the precedence of unparenthesized
// replacements. Expressions use signed comparisons and bounded 64-bit arithmetic.
class Condition {
    const Macros& macros;
    size_t& budget;
    std::vector<View> tokens;
    size_t pos=0;
    bool uncertain=false;

    void append(View token) {
        if (tokens.size()>=8192) invalid();
        tokens.push_back(token);
    }

    // The operand of defined is never expanded, even when it has a replacement.
    void defined(View& input) {
        bool grouped=input.starts_with('(');
        if (grouped) input.remove_prefix(1);
        auto name=identifier(input);
        if (name.empty()) invalid();
        if (grouped) {
            input=trim(input);
            if (!input.starts_with(')')) invalid();
            input.remove_prefix(1);
        }
        auto it=macros.find(name);
        if (it!=macros.end() && it->second.uncertain) append({});
        else append(it!=macros.end() ? "1" : "0");
    }

    // Borrow tokens from the current directive or the immutable macro environment.
    // Depth and byte limits prevent repeated substitutions from exhausting memory.
    void expand(View input,unsigned depth) {
        if (depth>48) invalid();
        charge(budget,input.size()+8);
        while (!input.empty()) {
            input=trim(input);
            if (input.empty()) break;
            if (letter(input.front())) {
                View name=identifier(input);
                if (name=="defined") {
                    input=trim(input);
                    defined(input);
                } else if (auto it=macros.find(name);it!=macros.end() && it->second.uncertain) {
                    // A conditional definition can denote an object or a function.
                    // Treat either use as an opaque operand, including through aliases.
                    input=trim(input);
                    if (input.starts_with('(')) arguments(input);
                    append({});
                } else if (it!=macros.end() && !it->second.function) {
                    expand(it->second.body,depth+1);
                } else if (trim(input).starts_with('(')) {
                    input=trim(input);
                    bool unary=arguments(input);
                    if (it!=macros.end() && it->second.unary_constant && unary) {
                        charge(budget,it->second.body.size()+8);
                        append(it->second.body);
                    } else append({}); // Unknown operand, tracked when evaluated.
                } else append(name=="true" ? "1" : "0");
                continue;
            }
            size_t n=1;
            if (input.front()=='\'') {
                // Do not expand identifiers, spaces or operators inside quotes.
                n=input.starts_with("'\\")?4:3;
                if (input.size()<n || input[n-1]!='\'') invalid();
            } else if (digit(input.front())) {
                while (n<input.size() && (part(input[n]) || input[n]=='\'')) ++n;
            } else if (input.size()>=2) {
                auto pair=input.substr(0,2);
                if (pair=="&&" || pair=="||" || pair=="==" || pair=="!=" ||
                    pair=="<=" || pair==">=" || pair=="<<" || pair==">>") n=2;
            }
            append(input.substr(0,n));
            input.remove_prefix(n);
        }
    }

    // Generated keyword tables guard the execution character set with
    // comparisons such as 'A' == 65. Support unambiguous ASCII and standard
    // single-character escapes. Never guess the value of multichar constants.
    static int64_t character(View token) {
        if (token.size()==3 && token[1]>=' ' && token[1]<='~' && token[1]!='\'' && token[1]!='\\')
            return token[1];
        if (token.size()!=4 || token[1]!='\\') invalid();
        constexpr View codes="'\"?\\abfnrtv0";
        constexpr char values[]="'\"?\\\a\b\f\n\r\t\v\0";
        auto index=codes.find(token[2]);
        if (index==View::npos) invalid();
        return values[index];
    }

    // Parse integer constants without locale-dependent conversion or host evaluation.
    static int64_t integer(View token) {
        if (token.starts_with('\'')) return character(token);
        if (token.empty() || !digit(token.front())) invalid();
        while (!token.empty() && View("uUlL").find(token.back())!=View::npos) token.remove_suffix(1);
        int base=10;
        if (token.starts_with("0x") || token.starts_with("0X")) { base=16; token.remove_prefix(2); }
        else if (token.starts_with("0b") || token.starts_with("0B")) { base=2; token.remove_prefix(2); }
        else if (token.starts_with('0')) base=8;
        String compact;
        if (token.find('\'')!=View::npos) {
            for (char c:token) if (c!='\'') compact+=c;
            token=compact;
        }
        if (token.empty()) invalid();
        uint64_t value=0;
        auto last=token.data()+token.size();
        auto result=std::from_chars(token.data(),last,value,base);
        if (result.ptr!=last || result.ec!=std::errc{}) invalid();
        return int64_t(value);
    }

    // Parentheses and unary operators bind more tightly than this table.
    static int precedence(View op) {
        if (op=="||") return 1;
        if (op=="&&") return 2;
        if (op=="|") return 3;
        if (op=="^") return 4;
        if (op=="&") return 5;
        if (op=="==" || op=="!=") return 6;
        if (op=="<" || op==">" || op=="<=" || op==">=") return 7;
        if (op=="<<" || op==">>") return 8;
        if (op=="+" || op=="-") return 9;
        if (op=="*" || op=="/" || op=="%") return 10;
        return 0;
    }

    // Use unsigned intermediate arithmetic for wrapping operations and guard
    // division, remainder and shifts before evaluating either operand pair.
    static int64_t apply(View op,int64_t a,int64_t b) {
        if (op=="||") return a || b;
        if (op=="&&") return a && b;
        if (op=="|") return a|b;
        if (op=="^") return a^b;
        if (op=="&") return a&b;
        if (op=="==") return a==b;
        if (op=="!=") return a!=b;
        if (op=="<") return a<b;
        if (op==">") return a>b;
        if (op=="<=") return a<=b;
        if (op==">=") return a>=b;
        if (op=="+") return int64_t(uint64_t(a)+uint64_t(b));
        if (op=="-") return int64_t(uint64_t(a)-uint64_t(b));
        if (op=="*") return int64_t(uint64_t(a)*uint64_t(b));
        if (op=="<<" || op==">>") {
            if (b<0 || b>=64) invalid();
            return op=="<<" ? int64_t(uint64_t(a)<<b) : a>>b;
        }
        if (!b || (a==INT64_MIN && b==-1)) invalid();
        return op=="/" ? a/b : a%b;
    }

    bool accept(View symbol) {
        if (pos==tokens.size() || tokens[pos]!=symbol) return false;
        ++pos;
        return true;
    }

    // Parse disabled operands for syntax only. In particular 0 && (1/0)
    // never evaluates the invalid division in its right-hand side.
    int64_t expression(int minimum,bool live,unsigned depth) {
        if (depth>96 || pos==tokens.size()) invalid();
        int64_t left=0;
        if (accept({})) {
            if (live) uncertain=true;
        } else if (accept("(")) {
            left=expression(1,live,depth+1);
            if (!accept(")")) invalid();
        } else if (accept("!")) left=!expression(11,live,depth+1);
        else if (accept("~")) left=~expression(11,live,depth+1);
        else if (accept("-")) left=int64_t(0-uint64_t(expression(11,live,depth+1)));
        else if (accept("+")) left=expression(11,live,depth+1);
        else left=integer(tokens[pos++]);
        while (pos<tokens.size()) {
            View op=tokens[pos];
            int rank=precedence(op);
            if (rank<minimum) break;
            ++pos;
            bool active=live && !(op=="&&" && !left) && !(op=="||" && left);
            auto right=expression(rank+1,active,depth+1);
            if (live) left=apply(op,left,right);
        }
        if (minimum==1 && accept("?")) {
            auto yes=expression(1,live && left,depth+1);
            if (!accept(":")) invalid();
            auto no=expression(1,live && !left,depth+1);
            left=left ? yes : no;
        }
        return left;
    }
public:
    Condition(const Macros& env,size_t& remaining):macros(env),budget(remaining) {}
    // Require the entire expression, never accept an unsupported trailing operator.
    Choice test(View source) {
        expand(source,0);
        auto result=expression(1,true,0);
        if (pos!=tokens.size()) invalid();
        if (uncertain) return Choice::unknown;
        return result ? Choice::on : Choice::off;
    }
};
}
