#include "regex_hosts.hpp"
#include <algorithm>
#include <initializer_list>
#include <optional>

namespace ct::queries {
namespace {
using View=std::string_view;
constexpr View whitespace=" \t\r\n";

// Context recognition never traverses the full host file for a single literal.
View trim(View text) {
    auto i=text.find_first_not_of(whitespace);
    return i==View::npos?View{}:text.substr(i,text.find_last_not_of(whitespace)-i+1);
}

bool identifier(unsigned char c) {
    return c>=128 || c=='_' || c=='$' || (c>='0' && c<='9') ||
           (c>='a' && c<='z') || (c>='A' && c<='Z');
}

// Match a complete API suffix, excluding similarly named third-party functions.
bool ends(View text,View token) {
    return text.ends_with(token) &&
           (text.size()==token.size() || !identifier(text[text.size()-token.size()-1]));
}

bool any(View text,std::initializer_list<View> names) {
    for (auto name:names) if (ends(text,name)) return true;
    return false;
}

// A receiver, nested call or literal in argument one may itself contain
// commas. Stop at another argument or a statement instead of guessing.
View second_argument(View prefix) {
    unsigned depth=0;
    char quote=0;
    for (size_t i=prefix.size();i;) {
        char c=prefix[--i];
        if (c=='"' || c=='\'') {
            size_t p=i;
            while (p && prefix[p-1]=='\\') --p;
            if ((i-p)%2==0) {
                if (!quote) quote=c;
                else if (quote==c) quote=0;
            }
        } else if (!quote) {
            if (c==')' || c==']') ++depth;
            else if (depth && (c=='(' || c=='[')) --depth;
            else if (!depth && c=='(') return trim(prefix.substr(0,i));
            else if (!depth && (c==',' || c==';' || c=='{' || c=='}')) break;
        }
    }
    return {};
}

// Recognize only the pattern argument. Inputs and replacement strings
// frequently look like regexes themselves, especially group substitutions.
bool pattern_argument(View prefix,View provider) {
    if (prefix.ends_with(',')) {
        if (provider!="native-csharp" && provider!="native-c" && provider!="native-cpp") return false;
        auto call=second_argument(prefix.substr(0,prefix.size()-1));
        if (provider=="native-csharp") {
            return any(call,{"Regex.Match","Regex.Matches","Regex.IsMatch","Regex.Split",
                             "Regex.Replace","Regex.Count","Regex.EnumerateMatches"});
        }
        return ends(call,"regcomp");
    }
    if (!prefix.ends_with('(') && !(provider=="native-cpp" && prefix.ends_with('{'))) return false;
    auto call=trim(prefix.substr(0,prefix.size()-1));
    if (provider=="native-python") {
        auto dot=call.rfind('.');
        if (dot==View::npos || !any(call.substr(0,dot),{"re","regex"})) return false;
        auto name=call.substr(dot+1);
        return name=="compile" || name=="match" || name=="fullmatch" || name=="search" ||
               name=="sub" || name=="subn" || name=="split" || name=="findall" || name=="finditer";
    }
    if (provider=="native-csharp") return any(call,{"Regex","GeneratedRegex","GeneratedRegexAttribute"});
    if (provider=="native-java") return any(call,{"Pattern.compile","Pattern.matches"}) ||
        call.ends_with(".matches") || call.ends_with(".replaceAll") ||
        call.ends_with(".replaceFirst") || call.ends_with(".split");
    if (provider=="native-javascript" || provider=="native-typescript")
        return ends(call,"RegExp") || call.ends_with(".match") || call.ends_with(".search");
    if (provider=="native-go") return any(call,{"regexp.Compile","regexp.MustCompile","regexp.Match",
        "regexp.MatchString","regexp.MatchReader","regexp.CompilePOSIX","regexp.MustCompilePOSIX"});
    if (provider=="native-rust") return any(call,{"Regex::new","RegexBuilder::new"});
    if (provider!="native-cpp") return false;
    if (any(call,{"std::regex","std::wregex","regex","wregex"})) return true;
    // Direct initialization, e.g. std::regex token(R"(\d+)");
    while (!call.empty() && identifier(call.back())) call.remove_suffix(1);
    return any(trim(call),{"std::regex","std::wregex","regex","wregex"});
}

// Allow a local result assignment, provided that its target is distinct
// from the pattern. Reject branches, field writes and extra expressions.
View immediate_call(View name,View after) {
    if (after.starts_with(';')) after=trim(after.substr(1));
    after=after.substr(0,after.find_first_of(";\r\n{}#/"));
    auto eq=after.find('=');
    if (eq!=View::npos && eq<after.find('(')) {
        auto left=trim(after.substr(0,eq));
        if (left.ends_with(':')) left=trim(left.substr(0,left.size()-1));
        if (left.empty() || ends(left,name)) return {};
        for (char c:left) if (!identifier(c) && c!=' ' && c!='\t') return {};
        after=trim(after.substr(eq+1));
    }
    if (after.starts_with("return ")) after=trim(after.substr(7));
    if (after.starts_with("new ")) after=trim(after.substr(4));
    auto callee=trim(after.substr(0,after.find('(')));
    for (char c:callee) if (!identifier(c) && c!='.' && c!=':') return {};
    return after;
}

struct Site {
    View prefix,suffix;
};

// Keep the call's own context for dialect and flags, even when the argument
// is a local. A literal inside the call cannot be a reference to that local.
std::optional<Site> adjacent(View name,View after,View provider) {
    auto call=immediate_call(name,after);
    auto args=call.substr(0,call.find_first_of("=\"'"));
    for (auto at=args.find(name);at!=View::npos;at=args.find(name,at+name.size())) {
        auto prefix=trim(args.substr(0,at));
        if (prefix.find('(')!=prefix.rfind('(')) continue;
        auto suffix=trim(call.substr(at+name.size()));
        if ((suffix.starts_with(')') || suffix.starts_with(',')) &&
            pattern_argument(prefix,provider)) return Site{prefix,suffix};
    }
    return {};
}

// Explicit variable names or language annotations can identify patterns
// stored for later use. Generic names such as "pattern" need API evidence.
std::optional<Site> stored(View before,View after,View provider) {
    if (before.ends_with("/* regex */") || before.ends_with("/* language=RegExp */")) return Site{};
    if (!before.ends_with('=')) return {};
    auto left=trim(before.substr(0,before.size()-1));
    if (provider=="native-go" && left.ends_with(':')) left=trim(left.substr(0,left.size()-1));
    auto pos=left.size();
    while (pos && identifier(left[pos-1])) --pos;
    auto name=left.substr(pos);
    if (name.empty()) return {};
    if (!pos || left[pos-1]!='.') {
        if (auto use=adjacent(name,after,provider)) return use;
    }
    if (name=="regex" || name=="regexp" || name=="REGEX" || name=="REGEXP" ||
        name.ends_with("_regex") || name.ends_with("_regexp") || name.ends_with("_REGEX") ||
        name.ends_with("_REGEXP") || name.ends_with("Regex") || name.ends_with("RegExp")) return Site{};
    return {};
}

// Map a host to a default syntax family. C regcomp also occurs in C++.
View dialect(View provider,View prefix) {
    if (provider=="native-python") return "python";
    if (provider=="native-csharp") return "dotnet";
    if (provider=="native-java") return "java";
    if (provider=="native-javascript" || provider=="native-typescript") return "javascript";
    if (provider=="native-c" || (prefix.ends_with(',') && provider=="native-cpp")) return "posix";
    if (provider=="native-cpp") return "ecmascript";
    if (provider=="native-go" || provider=="native-rust") return "re2";
    return {};
}

// Read only literal flags of the RegExp constructor, never their expression.
std::optional<std::string> js_flags(View tail) {
    if (tail.size()<2 || (tail[0]!='"' && tail[0]!='\'' && tail[0]!='`')) return {};
    auto end=tail.find(tail[0],1);
    if (end==View::npos || end>9 || !trim(tail.substr(end+1)).starts_with(')')) return {};
    auto suffix=tail.substr(1,end-1);
    if (!javascript_flags(suffix)) return {};
    return std::string(suffix);
}

// Convert an exact option name from the selected host's API.
char option(View token,View syntax) {
    if (syntax=="python" && (token.starts_with("re.") || token.starts_with("regex."))) {
        auto key=token.substr(token.find('.')+1);
        if (key=="X" || key=="VERBOSE") return 'x';
        if (key=="I" || key=="IGNORECASE") return 'i';
        if (key=="M" || key=="MULTILINE") return 'm';
        if (key=="S" || key=="DOTALL") return 's';
        if (key=="A" || key=="ASCII") return 'a';
        if (key=="L" || key=="LOCALE") return 'L';
        if (key=="U" || key=="UNICODE") return 'u';
    } else if (syntax=="dotnet") {
        if (ends(token,"RegexOptions.IgnorePatternWhitespace")) return 'x';
        if (ends(token,"RegexOptions.ExplicitCapture")) return 'n';
        if (ends(token,"RegexOptions.IgnoreCase")) return 'i';
        if (ends(token,"RegexOptions.Multiline")) return 'm';
        if (ends(token,"RegexOptions.Singleline")) return 's';
    } else if (syntax=="java") {
        if (ends(token,"Pattern.COMMENTS")) return 'x';
        if (ends(token,"Pattern.CASE_INSENSITIVE")) return 'i';
        if (ends(token,"Pattern.DOTALL")) return 's';
        if (ends(token,"Pattern.MULTILINE")) return 'm';
        if (ends(token,"Pattern.UNICODE_CASE")) return 'u';
        if (ends(token,"Pattern.UNICODE_CHARACTER_CLASS")) return 'U';
        if (ends(token,"Pattern.UNIX_LINES")) return 'd';
    } else if (syntax=="posix") {
        if (token=="REG_EXTENDED") return 'E';
        if (token=="REG_ICASE") return 'i';
    } else if (syntax=="ecmascript" && ends(token,"icase")) return 'i';
    return 0;
}

// Skip simple input and replacement strings to reach trailing options.
// A raw, verbatim or multiline string is a conservative stopping point.
View after_string(View text) {
    char quote=text.front();
    if (text.size()>=3 && text[1]==quote && text[2]==quote) return {};
    for (size_t i=1;i<text.size();++i) {
        if (text[i]=='\\') ++i;
        else if (text[i]==quote) return text.substr(i+1);
    }
    return {};
}

// Stop at comments and nested calls. Explicit literal mode disables regex syntax.
std::optional<std::string> flags(View tail,View syntax) {
    if (!tail.starts_with(',')) return std::string{};
    tail=trim(tail.substr(1));
    if (syntax=="javascript") return js_flags(tail);
    std::string result;
    while (!tail.empty()) {
        if (tail.front()=='"' || tail.front()=='\'') {
            tail=after_string(tail);
            continue;
        }
        if (View("(){};/#@").find(tail.front())!=View::npos) break;
        auto end=tail.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.:");
        auto token=tail.substr(0,end);
        if (syntax=="java" && ends(token,"Pattern.LITERAL")) return {};
        auto flag=option(token,syntax);
        if (flag && result.find(flag)==std::string::npos) result+=flag;
        if (end==View::npos) break;
        tail.remove_prefix(end?end:1);
    }
    return result;
}

// Skip trivia between a literal and the next token. If a comment exceeds
// the lookahead budget, a continuation cannot be ruled out.
std::optional<View> continuation(View text,bool python) {
    auto suffix=text.substr(0,512);
    while (true) {
        auto pos=suffix.find_first_not_of(whitespace);
        if (pos==View::npos) {
            if (text.size()>512) return {};
            return suffix;
        }
        auto token=suffix.substr(pos);
        if (python?token.starts_with('#'):token.starts_with("//")) {
            auto newline=token.find_first_of("\r\n");
            if (newline==View::npos) {
                if (text.size()>512) return {};
                return View{};
            }
            suffix=token.substr(newline);
        } else if (!python && token.starts_with("/*")) {
            auto end=token.find("*/",2);
            if (end==View::npos) return {};
            suffix=token.substr(end+2);
        } else return suffix;
    }
}

// Only a complete stored literal can be interpreted independently. In
// particular, exclude adjacent, prefixed strings and conditional branches.
bool complete(View suffix) {
    auto pos=suffix.find_first_not_of(" \t");
    if (pos==View::npos) return true;
    return View("\r\n;,)}]").find(suffix[pos])!=View::npos;
}
}

View regex_dialect(View provider) { return dialect(provider,{}); }

// Reject a partial expression on either side, including a continuation
// hidden behind a comment. Keep both lookarounds independent of file size.
bool complete_literal(View text,View provider,const Literal& lit) {
    if (lit.previous && View("+\"'\x60").find(text[lit.previous-1])!=View::npos) return false;
    auto next=continuation(text.substr(lit.end),provider=="native-python");
    if (!next) return false;
    auto token=trim(*next);
    if (token.empty()) return true;
    if (View("+%.\"'\x60").find(token.front())!=View::npos) return false;
    if (complete(*next) || token.starts_with(':')) return true;
    auto gap=size_t(next->data()-text.data())-lit.end;
    return text.substr(lit.end,gap).find_first_of("\r\n")!=View::npos;
}

RegexUse regex_use(View text,View provider,const Literal& lit) {
    if (lit.regex) return {"javascript",lit.flags};
    auto length=std::min<size_t>(512,lit.start);
    auto before=trim(text.substr(lit.start-length,length));
    auto prefix=before;
    if ((provider=="native-python" && before.ends_with('=')) ||
        (provider=="native-csharp" && before.ends_with(':'))) {
        auto key=trim(before.substr(0,before.size()-1));
        if (ends(key,"pattern")) prefix=trim(key.substr(0,key.size()-7));
    }
    bool direct=pattern_argument(prefix,provider);
    const RegexUse suppressed{{},{},true};
    auto suffix=continuation(text.substr(lit.end),provider=="native-python");
    if (!suffix) return direct || stored(before,{},provider)?suppressed:RegexUse{};
    auto after=trim(*suffix);
    if (direct) {
        // Require a complete argument. This rules out adjacent raw literals,
        // conditional expressions, interpolation helpers and concatenation.
        if (!after.starts_with(')') && !after.starts_with(',') &&
            !(provider=="native-cpp" && after.starts_with('}'))) return suppressed;
    } else {
        auto use=stored(before,after,provider);
        if (!use) return {};
        if (!complete(*suffix) || after.starts_with('+') || after.starts_with('%') ||
            after.starts_with('.') || after.starts_with('"') || after.starts_with('\'') ||
            after.starts_with('[')) return suppressed;
        prefix=use->prefix;
        after=use->suffix;
    }
    auto syntax=dialect(provider,prefix);
    auto modifiers=flags(after,syntax);
    if (!modifiers) return suppressed;
    return {std::string(syntax),*modifiers};
}
}
