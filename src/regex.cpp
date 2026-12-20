#include "regex.hpp"
#include "documents.hpp"
#include <charconv>

namespace ct::documents {
namespace {
bool digit(char c) { return c>='0' && c<='9'; }
bool octal(char c) { return c>='0' && c<='7'; }
bool has(View chars,char c) { return chars.find(c)!=View::npos; }

// Convert a complete decimal token without wrapping on long inputs.
Id number(View digits) {
    Id value=0;
    auto end=digits.data()+digits.size();
    auto parsed=std::from_chars(digits.data(),end,value);
    if (parsed.ec!=std::errc{} || parsed.ptr!=end) throw Invalid{};
    return value;
}

struct Options {
    bool extended=false;
    bool explicitCapture=false;
};

struct Frame {
    Id parent;
    Options options;
    bool repeatable=false;
};

// A pending reference borrows its label until the owning expression finishes.
// Some dialects permit forward references and .NET numbers named groups last.
struct Reference {
    Id node;
    Pos pos;
    View label;
};

class Pattern {
    View text,dialect,flags;
    bool basic;
    Lines lines;
    Output output;
    size_t i=0;
    std::vector<Frame> stack;
    std::unordered_map<View,Id> names;
    std::vector<Id> slots{missing},namedSlots;
    std::vector<Reference> references;

    char peek(size_t ahead=0) const {
        return i+ahead<text.size()?text[i+ahead]:'\0';
    }
    bool take(View token) {
        if (!text.substr(i).starts_with(token)) return false;
        i+=token.size();
        return true;
    }
    Frame& frame() { return stack.back(); }

    // All operators are visited in source order, including those in nested
    // groups. Keep only their labels, never the body of a literal or a class.
    Id emit(size_t at,View kind,View label,View signature={}) {
        auto pos=lines.location(text.substr(at));
        auto id=output.node(pos,label,kind,signature);
        if (id>16384) throw Invalid{};
        output.local_link(frame().parent,id,pos,"contains");
        return id;
    }

    // Unnamed groups can be numbered immediately in all supported dialects.
    Id capture(size_t at,View name={}) {
        String slot=std::to_string(slots.size());
        Id id=emit(at,"regex-capture",name.empty()?View(slot):name,slot);
        if (!name.empty() && !names.emplace(name,id).second) throw Invalid{};
        if (!name.empty() && dialect=="dotnet") namedSlots.push_back(id);
        else slots.push_back(id);
        return id;
    }

    // Consume a delimited group label. Limit how much of a candidate name
    // can enter the graph, including non-ASCII identifiers.
    View label(char end,bool numeric=false) {
        auto begin=i;
        if (numeric && digit(peek())) {
            while (digit(peek())) ++i;
        } else {
            if (digit(peek())) throw Invalid{};
            while ((word(peek()) && peek()!='-') || (peek()=='$' && dialect=="javascript")) ++i;
        }
        View result=text.substr(begin,i-begin);
        if (result.empty() || result.size()>256 || peek()!=end) throw Invalid{};
        ++i;
        return result;
    }

    // Named slots are available on declaration. Numeric references to named
    // groups in .NET must wait until the ordinary slots have all been seen.
    Id target(View key) const {
        if (digit(key.front())) {
            auto slot=number(key);
            return slot<slots.size()?slots[slot]:missing;
        }
        auto item=names.find(key);
        return item==names.end()?missing:item->second;
    }

    // Group tests are distinct from backreferences. Python backreferences
    // require an already closed group, even inside a nested expression.
    void reference(size_t at,View name,bool condition=false) {
        if (dialect=="re2" || name.empty() || name.size()>256) throw Invalid{};
        if (dialect=="python" && !condition) {
            auto id=target(name);
            if (id==missing) throw Invalid{};
            for (auto& scope:stack) if (scope.parent==id) throw Invalid{};
        }
        Id id=emit(at,condition?"regex-condition":"regex-backreference",name);
        references.push_back({id,lines.location(text.substr(at)),name});
        frame().repeatable=!condition;
    }

    // Finalize numbering before linking. Ambiguous or missing targets invalidate
    // the pattern as a unit so a bad suffix cannot leave plausible partial facts.
    Facts finish() {
        slots.insert(slots.end(),namedSlots.begin(),namedSlots.end());
        for (auto& ref:references) {
            auto id=target(ref.label);
            if (id==missing) throw Invalid{};
            output.local_link(ref.node,id,ref.pos,"references");
        }
        auto facts=output.finish();
        for (size_t slot=slots.size()-namedSlots.size();slot<slots.size();++slot)
            facts.nodes[slots[slot]].signature=std::to_string(slot);
        return facts;
    }

    // Restrict this fallback to mode letters. For example PCRE (?R)
    // denotes recursion and must not be mistaken for a modifier.
    View inline_flags() const {
        if (dialect=="python") return "aiLmsux";
        if (dialect=="dotnet") return "imnsx";
        if (dialect=="java") return "idmsuxU";
        if (dialect=="javascript") return "ims";
        if (dialect=="re2") return "imsUxRu";
        if (dialect=="pcre") return "imsxnJU";
        return {};
    }

    // Incrementally scoped x and n change the interpretation of subsequent
    // tokens. Other flags remain visible as evidence on the group itself.
    void options(size_t at) {
        auto mode=frame().options;
        auto allowed=inline_flags();
        bool enable=true;
        auto begin=i;
        while (i<text.size() && peek()!=':' && peek()!=')') {
            char c=text[i++];
            if (c=='-' && enable) { enable=false; continue; }
            if (!has(allowed,c)) throw Invalid{};
            if (c=='x') mode.extended=enable;
            if (c=='n') mode.explicitCapture=enable;
        }
        auto token=text.substr(begin,i-begin);
        if (token.empty() || token.size()>24 || token.back()=='-') throw Invalid{};
        if (take(":")) {
            auto id=emit(at,"regex-group","scoped-flags",token);
            stack.push_back({id,mode});
        } else if (take(")")) {
            if (dialect=="javascript" || (dialect=="python" && !enable)) throw Invalid{};
            emit(at,"regex-flags",token);
            frame().options=mode;
            frame().repeatable=false;
        } else throw Invalid{};
    }

    // Disambiguate lookbehind before the named capture introducer.
    Id group(size_t at) {
        if (take(":")) return emit(at,"regex-group","noncapturing");
        if (dialect=="python" || dialect=="pcre" || dialect=="re2") {
            if (take("P<")) return capture(at,label('>'));
        }
        if (dialect!="re2") {
            if (take("=")) return emit(at,"regex-assertion","lookahead");
            if (take("!")) return emit(at,"regex-assertion","negative-lookahead");
            if (take("<=")) return emit(at,"regex-assertion","lookbehind");
            if (take("<!")) return emit(at,"regex-assertion","negative-lookbehind");
            if (dialect!="javascript" && dialect!="ecmascript" && take(">"))
                return emit(at,"regex-group","atomic");
        }
        if (dialect!="python" && dialect!="ecmascript" && take("<")) return capture(at,label('>'));
        if ((dialect=="dotnet" || dialect=="pcre") && take("'")) return capture(at,label('\''));
        return missing;
    }

    // A parenthesized comment is opaque even when verbose mode is disabled.
    void comment() {
        while (i<text.size()) {
            if (take(")")) return;
            if (take("\\") && i==text.size()) throw Invalid{};
            ++i;
        }
        throw Invalid{};
    }

    // Track nesting explicitly to bound memory independently of the C++ stack.
    void open(size_t at) {
        if (stack.size()>256) throw Invalid{};
        auto mode=frame().options;
        if (basic || !take("?")) {
            Id id=mode.explicitCapture?emit(at,"regex-group","noncapturing"):capture(at);
            stack.push_back({id,mode});
        } else if (dialect=="posix") throw Invalid{};
        else if (take("#")) {
            if (dialect!="dotnet" && dialect!="python" && dialect!="pcre") throw Invalid{};
            comment();
        } else if (take("P=")) {
            if (dialect!="python" && dialect!="pcre") throw Invalid{};
            reference(at,label(')'));
        } else if (take("(")) {
            if (dialect!="dotnet" && dialect!="python" && dialect!="pcre") throw Invalid{};
            Id id=emit(at,"regex-group","conditional");
            stack.push_back({id,mode});
            size_t start=i;
            reference(start,label(')',true),true);
        } else {
            Id id=group(at);
            if (id==missing) options(at);
            else stack.push_back({id,mode});
        }
    }

    // Consume a bracket expression without interpreting groups or references
    // inside it. Java intersections and JS Unicode sets may nest other sets.
    void character_class(size_t at) {
        bool js=dialect=="javascript" || dialect=="ecmascript";
        bool nested=dialect=="java" || (js && has(flags,'v'));
        unsigned depth=1;
        take("^");
        if (!js) take("]");
        while (i<text.size()) {
            char c=text[i++];
            if (c=='\\') {
                if (i==text.size()) throw Invalid{};
                ++i;
            } else if (c=='[' && !js && has(":.=",peek()) &&
                       (dialect=="posix" || dialect=="pcre" || dialect=="re2")) {
                char end=text[i++];
                while (i<text.size() && !(peek()==end && peek(1)==']')) ++i;
                if (i==text.size()) throw Invalid{};
                i+=2;
            } else if (c=='[' && (nested || (dialect=="dotnet" && text[i-2]=='-'))) {
                if (++depth>256) throw Invalid{};
            } else if (c==']' && !--depth) {
                emit(at,"regex-character-class","bracket");
                frame().repeatable=true;
                return;
            }
        }
        throw Invalid{};
    }

    // Python uses at most two digits for a reference. Leading zero and
    // three octal digits denote character escapes even if such a group exists.
    void numeric_escape(size_t at) {
        if (peek()=='0' || ((dialect=="python" || dialect=="re2") &&
                             octal(peek()) && octal(peek(1)) && octal(peek(2)))) {
            for (int count=0;count<3 && octal(peek());++count) ++i;
            return;
        }
        auto begin=i;
        while (digit(peek()) && (dialect!="python" || i-begin<2)) ++i;
        reference(at,text.substr(begin,i-begin));
    }

    // Quoted spans can contain metacharacters, even unmatched delimiters.
    void quoted() {
        auto end=text.find("\\E",i);
        if (end==View::npos) i=text.size();
        else i=end+2;
    }

    // A property name or braced code point is not a quantifier. Keep its
    // contents opaque to avoid publishing data-dependent values.
    void property() {
        if (!take("{")) return;
        auto end=text.find('}',i);
        if (end==View::npos || end==i) throw Invalid{};
        i=end+1;
    }

    // Examine escapes outside classes only. Host decoding has already removed
    // the extra quoting layer in ordinary programming-language strings.
    void escape(size_t at) {
        if (i==text.size()) throw Invalid{};
        frame().repeatable=true;
        if (digit(peek())) { numeric_escape(at); return; }
        char c=text[i++];
        if (c=='k' && dialect!="python") {
            if (take("<")) reference(at,label('>',dialect=="dotnet"));
            else if (take("'")) reference(at,label('\''));
            else if (take("{")) reference(at,label('}'));
            else throw Invalid{};
        } else if (c=='g' && dialect=="pcre" && take("{")) {
            reference(at,label('}',true));
        } else if (c=='Q' && (dialect=="java" || dialect=="pcre" || dialect=="re2")) {
            quoted();
        } else if (has("pP",c)) {
            property();
            emit(at,"regex-character-class",text.substr(at,2));
        } else if (has("xuN",c) && peek()=='{') property();
        else if (has("dDsSwW",c)) emit(at,"regex-character-class",text.substr(at,2));
        else if (has("bBAzZG",c)) {
            emit(at,"regex-assertion",text.substr(at,2));
            frame().repeatable=false;
        }
    }

    // Only consume braces with a complete numeric range. Literal braces are
    // permitted by several common dialects, including Python.
    bool range() {
        size_t begin=i;
        while (digit(peek())) ++i;
        auto low=text.substr(begin,i-begin);
        bool comma=take(",");
        size_t next=i;
        if (comma) while (digit(peek())) ++i;
        auto high=text.substr(next,i-next);
        if (low.empty() && (!comma || dialect!="python")) return false;
        if (!take(basic?"\\}":"}")) return false;
        auto minimum=low.empty()?0:number(low);
        if (!high.empty() && number(high)<minimum) throw Invalid{};
        return true;
    }

    // Preserve bounded ranges, laziness and possessive suffixes as one token.
    void repeat(size_t at,char c) {
        if (c=='{' && !range()) {
            i=at+(basic?2:1);
            frame().repeatable=true;
            return;
        }
        if (!frame().repeatable) throw Invalid{};
        if (!basic && dialect!="posix" && (peek()=='?' || peek()=='+')) ++i;
        View token=text.substr(at,i-at);
        if (token.size()>32) throw Invalid{};
        emit(at,"regex-quantifier",token);
        frame().repeatable=false;
    }

    // POSIX basic expressions invert the escaping of most grouping operators.
    void token() {
        auto at=i;
        char c=text[i++];
        if (frame().options.extended) {
            if (space(c) || c=='\f' || c=='\v') return;
            if (c=='#') {
                while (i<text.size() && peek()!='\n') ++i;
                return;
            }
        }
        if (basic) {
            if (has("()|+?{",c)) { frame().repeatable=true; return; }
            if (c=='\\' && has("()|+?{",peek())) c=text[i++];
        }
        if (c=='\\') escape(at);
        else if (c=='[') character_class(at);
        else if (c=='(') open(at);
        else if (c==')') {
            if (stack.size()==1) throw Invalid{};
            stack.pop_back();
            frame().repeatable=true;
        } else if (c=='|') {
            emit(at,"regex-alternation","|");
            frame().repeatable=false;
        } else if (has("*+?{",c)) repeat(at,c);
        else if (c=='^' || c=='$') {
            emit(at,"regex-assertion",text.substr(at,1));
            frame().repeatable=false;
        } else {
            if (c=='.') emit(at,"regex-character-class","any");
            frame().repeatable=true;
        }
    }

public:
    Pattern(const File& input,View kind,View modifiers):
        text(input.text),dialect(kind),flags(modifiers),
        basic(kind=="posix" && !has(flags,'E')),lines(text),output(input,"native-regex") {}

    // Standalone patterns include any final newline. Their EOF is a unique
    // anchor even if the first character is itself a structural operator.
    Facts run(bool embedded) {
        if (text.size()>(1u<<20) || flags.size()>32 || text.find('\0')!=View::npos) throw Invalid{};
        Pos root=embedded?Pos{1,UINT32_MAX-1}:Lines(text).location(text.substr(text.size()));
        String signature(dialect);
        if (!flags.empty()) signature+=" "+String(flags);
        output.node(root,"Regex","regex",signature);
        stack.push_back({0,{has(flags,'x'),has(flags,'n')}});
        while (i<text.size()) token();
        if (stack.size()!=1) throw Invalid{};
        return finish();
    }
};
}

// Publish all or none of the local structural facts. This scanner does not
// establish engine-specific validity, match a string or expand repetitions.
Facts regex_pattern(const File& expression,std::string_view dialect,
                    std::string_view flags,bool embedded) {
    try { return Pattern(expression,dialect,flags).run(embedded); }
    catch (const Invalid&) {
        Facts failed;
        failed.errors=1;
        return failed;
    }
}
}
