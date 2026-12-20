#include "json_path.hpp"
#include "documents.hpp"

namespace ct::documents {
namespace {
// One forward scan of a decoded query. Predicate constants and numeric
// selectors are checked but never published in the graph.
class JsonPath {
    View text;
    Lines lines;
    Output output;
    size_t i=0,fields=0;
    Id root=missing;
    std::vector<FilterPattern>& filters;
    char peek() const { return i<text.size()?text[i]:'\0'; }
    bool digit() const { return peek()>='0' && peek()<='9'; }
    void spaces() { while (space(peek())) ++i; }
    bool take(View token) {
        if (!text.substr(i).starts_with(token)) return false;
        i+=token.size();
        return true;
    }
    void expect(View token) { if (!take(token)) throw Invalid{}; }

    // Preserve occurrence positions for repeated accesses and filters.
    void field(size_t offset,View name) {
        if (++fields>512 || name.empty() || name.size()>512) throw Invalid{};
        auto pos=lines.location(text.substr(offset));
        Id id=output.node(pos,name,"jsonpath-field");
        output.local_link(root,id,pos,"contains");
    }

    // Dotted selectors include Newtonsoft-style hyphenated names. Other
    // punctuation requires a quoted bracket selector.
    void member() {
        auto start=i;
        if (!word(peek()) || digit() || peek()=='-') throw Invalid{};
        while (word(peek())) ++i;
        field(start,text.substr(start,i-start));
    }

    // Consume one UTF-16 escape unit and reject incomplete escapes.
    unsigned unit() {
        unsigned value=0;
        for (int n=0;n<4;++n) {
            char c=peek();
            value*=16;
            if (digit()) value+=c-'0';
            else if (c>='A' && c<='F') value+=c-'A'+10;
            else if (c>='a' && c<='f') value+=c-'a'+10;
            else throw Invalid{};
            ++i;
        }
        return value;
    }

    // Keep escaped Unicode field names consistent with literal UTF-8.
    void unicode(String* result) {
        unsigned cp=unit();
        if (cp>=0xd800 && cp<=0xdbff) {
            expect("\\u");
            unsigned low=unit();
            if (low<0xdc00 || low>0xdfff) throw Invalid{};
            cp=0x10000+(cp-0xd800)*1024+(low-0xdc00);
        } else if (cp>=0xdc00 && cp<=0xdfff) throw Invalid{};
        if (!result) return;
        if (cp<32) throw Invalid{};
        if (cp<128) { result->push_back(char(cp)); return; }
        if (cp<2048) result->push_back(char(192|(cp>>6)));
        else {
            if (cp<65536) result->push_back(char(224|(cp>>12)));
            else {
                result->push_back(char(240|(cp>>18)));
                result->push_back(char(128|((cp>>12)&63)));
            }
            result->push_back(char(128|((cp>>6)&63)));
        }
        result->push_back(char(128|(cp&63)));
    }

    // Only bracket keys retain decoded characters. A quoted predicate
    // value, even one that looks like another query, allocates no buffer.
    void quoted(String* result=nullptr) {
        char quote=text[i++];
        while (i<text.size()) {
            char c=text[i++];
            if (c==quote) return;
            if ((unsigned char)c<32) throw Invalid{};
            if (c=='\\') {
                if (i==text.size()) throw Invalid{};
                c=text[i++];
                if (c=='u') { unicode(result); continue; }
                if (c!=quote && c!='/' && c!='\\' &&
                    (result || View("bfnrt").find(c)==View::npos)) throw Invalid{};
            }
            if (result) result->push_back(c);
        }
        throw Invalid{};
    }

    // Numbers are consumed lexically, without conversion or integer overflow.
    void digits() {
        if (!digit()) throw Invalid{};
        while (digit()) ++i;
    }
    void integer() {
        take("-");
        if (!take("0")) digits();
    }
    void number() {
        integer();
        if (take(".")) digits();
        if (take("e") || take("E")) {
            if (!take("+")) take("-");
            digits();
        }
    }

    // Index selectors and slices carry no field identity.
    void subscript() {
        if (peek()!=':') integer();
        for (unsigned n=0;n<2;++n) {
            spaces();
            if (!take(":")) return;
            spaces();
            if (digit() || peek()=='-') integer();
        }
    }

    // Only absolute and current-item paths can introduce names in filters.
    bool operand(unsigned depth) {
        spaces();
        if (peek()=='@' || peek()=='$') {
            path(depth,false);
            return true;
        }
        if (peek()=='"' || peek()=='\'') quoted();
        else if (!take("true") && !take("false") && !take("null")) number();
        return false;
    }

    // Keep escaped slashes inside the body and collect only recognized flags.
    void regex() {
        spaces();
        expect("/");
        auto start=i;
        while (i<text.size()) {
            if (take("/")) {
                auto end=i-1;
                while (i<text.size() && View("imsxg").find(peek())!=View::npos) ++i;
                filters.push_back({start,end,String(text.substr(end+1,i-end-1))});
                return;
            }
            if (take("\\") && i==text.size()) throw Invalid{};
            ++i;
        }
        throw Invalid{};
    }

    // Validate predicate structure, retaining both sides of path comparisons.
    void predicate(unsigned depth) {
        if (depth>32) throw Invalid{};
        do {
            spaces();
            if (take("!")) spaces();
            if (take("(")) {
                predicate(depth+1);
                expect(")");
            } else {
                bool boolean=text.substr(i).starts_with("true") || text.substr(i).starts_with("false");
                bool isPath=operand(depth);
                spaces();
                if (take("=~")) regex();
                else if (take("===") || take("!==") || take("==") || take("!=") ||
                         take("<=") || take(">=") || take("<>") || take("<") || take(">")) operand(depth);
                else if (!isPath && !boolean) throw Invalid{};
            }
            spaces();
        } while (take("&&") || take("||"));
    }

    // A bracket list may mix keys, filters, slices, wildcards and indices.
    void selectors(unsigned depth) {
        do {
            spaces();
            if (peek()=='"' || peek()=='\'') {
                size_t start=i+1;
                String name;
                quoted(&name);
                // The empty property is distinct from the root path.
                field(start,name.empty()?View("['']"):View(name));
            } else if (take("?")) predicate(depth+1);
            else if (!take("*")) subscript();
            spaces();
        } while (take(","));
        expect("]");
    }

    // Relative paths are allowed only at the outermost host API boundary.
    void path(unsigned depth,bool relative) {
        if (relative) {
            // In Newtonsoft JPath, $values is a property and an initial
            // double dot is recursive descent from the implicit root.
            if (peek()=='$' && i+1<text.size() && word(text[i+1])) {
                auto start=i++;
                while (word(peek())) ++i;
                field(start,text.substr(start,i-start));
            } else if (!take("$") && peek()!='[' && !text.substr(i).starts_with("..")) member();
        } else if (!take("$")) expect("@");
        for (;;) {
            spaces();
            if (take("[")) selectors(depth);
            else if (take(".")) {
                take(".");
                if (take("[")) selectors(depth);
                else if (!take("*")) member();
            } else return;
        }
    }
public:
    JsonPath(const File& f,std::vector<FilterPattern>& patterns):
        text(f.text),lines(text),output(f,"native-jsonpath"),filters(patterns) {}
    // Reserve a non-source coordinate so the first relative field can use 1:1.
    Facts run() {
        if (text.empty() || text.size()>16384) throw Invalid{};
        root=output.node({1,UINT32_MAX-1},"JSONPath","jsonpath");
        spaces();
        path(0,true);
        if (i!=text.size()) throw Invalid{};
        return output.finish();
    }
};
}

// Discard all staged output when a malformed suffix follows a valid prefix.
Facts json_path(const File& expression,std::vector<FilterPattern>& filters) {
    try { return JsonPath(expression,filters).run(); }
    catch (const Invalid&) {
        Facts failed;
        failed.errors=1;
        return failed;
    }
}
}
