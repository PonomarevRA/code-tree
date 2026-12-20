#include "lisp/reader.hpp"

namespace ct::lisp {
namespace {
// Closing a list completes one datum, as does a leaf. An abbreviation
// waits for that datum and a #; comment removes it before it becomes a
// child of an enclosing form. Neither case needs recursive descent.
class Parser {
    struct Frame { Id first; char close; };
    static constexpr char prefix='\'', discard=';';
    View input;
    size_t offset=0;
    Pos pos{1,1};
    Tree tree;
    std::vector<Frame> stack;

    char peek(size_t n=0) const { return n<input.size()-offset ? input[offset+n] : 0; }
    bool starts(View s) const { return input.substr(offset).starts_with(s); }
    static bool whitespace(char c) { return space(c) || c=='\f' || c=='\v'; }
    static char closing(char c) {
        if (c=='(') return ')';
        if (c=='[') return ']';
        if (c=='{') return '}';
        return 0;
    }
    static bool delimiter(char c) {
        return !c || whitespace(c) || closing(c) || c==')' || c==']' || c=='}' ||
               c=='"' || c==';' || c=='\'' || c=='`' || c==',';
    }

    // Input has already passed UTF-8 validation. Count columns in UTF-16,
    // including inside comments and across escaped line endings.
    void step() {
        if (!peek()) throw Invalid{};
        unsigned char c=input[offset++];
        if (c=='\r' || c=='\n') {
            if (c=='\r' && peek()=='\n') ++offset;
            ++pos.line;
            pos.column=1;
        } else if ((c&192)!=128) pos.column+=1+(c>=240);
    }
    void skip(size_t n) { while (n--) step(); }
    void line() { while (peek() && peek()!='\n' && peek()!='\r') step(); }

    // Block comments can nest independently of the surrounding lists.
    void block_comment() {
        skip(2);
        size_t depth=1;
        while (depth) {
            if (starts("#|")) { skip(2); ++depth; }
            else if (starts("|#")) { skip(2); --depth; }
            else step();
        }
    }

    // Read a string body without unescaping paths. Byte strings and
    // regular expressions use the same boundary but expose no contents.
    View string() {
        step();
        auto begin=offset;
        while (peek()!='"') {
            if (peek()=='\\') step();
            step();
        }
        auto value=input.substr(begin,offset-begin);
        step();
        return value;
    }

    // A Racket here string closes on a line equal to the raw marker.
    void here_string() {
        skip(3);
        auto begin=offset;
        line();
        auto marker=input.substr(begin,offset-begin);
        while (peek()) {
            step();
            begin=offset;
            line();
            if (input.substr(begin,offset-begin)==marker) return;
        }
        throw Invalid{};
    }

    // Consume a literal delimiter too, e.g. #\) must not close a list.
    void character() {
        skip(2);
        if (delimiter(peek()) || peek()=='|' || peek()=='\\') step();
        else while (!delimiter(peek())) step();
    }

    // Chez uses quoted standalone braces and a verbatim backslash in
    // bars. Restrict both spellings to the last quoted item of a list so
    // they cannot silently relax delimiter matching in ordinary programs.
    bool quoted_tail(size_t width) const {
        if (stack.size()<2 || tree.empty() || stack.back().close!=prefix ||
            tree.back().kind!=Kind::quote) return false;
        auto close=stack[stack.size()-2].close;
        return (close==')' || close==']') && peek(width)==close;
    }

    // Preserve escaped spellings and |quoted identifiers| as single views.
    // Ordinary symbols may contain punctuation such as -, /, ?, ! and :.
    View atom() {
        auto begin=offset;
        if (starts("|\\|") && quoted_tail(3)) {
            skip(3);
            return input.substr(begin,3);
        }
        bool barred=false;
        while (barred || !delimiter(peek())) {
            if (peek()=='\\') {
                step();
                if (peek()=='x') {
                    step();
                    while (hex(peek())) step();
                    if (peek()==';') step();
                    continue;
                }
            } else if (peek()=='|') barred=!barred;
            step();
        }
        if (offset==begin || offset-begin>1024) throw Invalid{};
        return input.substr(begin,offset-begin);
    }
    static bool hex(char c) {
        return (c>='0' && c<='9') || (c>='A' && c<='F') || (c>='a' && c<='f');
    }

    // Skip optional vector length prefixes and group compound literals
    // such as #u8(...) and #hash(...) under a single non-callable node.
    bool vector_tag(View s) const {
        if (!closing(peek()) || s.empty() || s.front()!='#') return false;
        if (s=="#" || s=="#u8" || s=="#vu8" || s=="#s" || s=="#fx" || s=="#fl" ||
            s=="#hash" || s=="#hasheq" || s=="#hasheqv" || s=="#hashalw") return true;
        return s.find_first_not_of("0123456789",1)==View::npos;
    }

    // A frame's first index either identifies its wrapper or marks the
    // size to restore when discarding a commented datum.
    void open(char close) {
        if (stack.size()>=4096) throw Invalid{};
        stack.push_back({Id(tree.size()),close});
    }

    // Complete any waiting abbreviations. An inner datum comment still
    // leaves an outer one waiting for the next non-commented datum.
    void complete() {
        while (!stack.empty()) {
            auto frame=stack.back();
            if (frame.close==discard) {
                tree.resize(frame.first);
                stack.pop_back();
                return;
            }
            if (frame.close!=prefix) return;
            tree[frame.first].end=Id(tree.size());
            stack.pop_back();
        }
    }

    // Keep punctuation and source position on the wrapper. Its children
    // start immediately after it, just like the members of a list.
    void wrapper(Kind kind,size_t width,char end=prefix) {
        open(end);
        tree.push_back({input.substr(offset,width),pos,kind,0});
        skip(width);
    }

    // Prefix forms own exactly one following datum, even across comments.
    bool abbreviation() {
        char c=peek();
        if (c=='\'') wrapper(Kind::quote,1);
        else if (c=='`') wrapper(Kind::quasiquote,1);
        else if (c==',') wrapper(Kind::unquote,peek(1)=='@'?2:1);
        else if (c=='#' && (peek(1)=='\'' || peek(1)=='`' || peek(1)==','))
            wrapper(Kind::syntax,starts("#,@")?3:2);
        else if (starts("#&")) wrapper(Kind::syntax,2);
        else if (c=='#' && peek(1)>='0' && peek(1)<='9') {
            // Keep a labelled graph datum opaque. In particular, #; must
            // discard the entire labelled value, including its contents.
            size_t n=2;
            while (peek(n)>='0' && peek(n)<='9') ++n;
            if (peek(n)!='=') return false;
            wrapper(Kind::syntax,n+1);
        } else return false;
        return true;
    }

    // Dispatch literals before opening delimiters can be interpreted as
    // applications. Only ordinary string values are needed by imports.
    void leaf() {
        auto begin=offset;
        auto start=pos;
        Kind kind=Kind::literal;
        View text;
        if (peek()=='"') {
            text=string();
            kind=Kind::string;
        } else if (starts("#\\")) character();
        else if (starts("#<<")) here_string();
        else {
            auto s=atom();
            if (vector_tag(s)) {
                open(closing(peek()));
                step();
                tree.push_back({input.substr(begin,offset-begin),start,Kind::vector,0});
                return;
            }
            if (peek()=='"' && (s=="#" || s=="#rx" || s=="#px" || s=="#rx#" || s=="#px#")) string();
            else if (s!="#t" && s!="#f" && s!="#true" && s!="#false" && s!="#T" && s!="#F") {
                text=s;
                kind=Kind::atom;
            }
        }
        tree.push_back({text,start,kind,Id(tree.size()+1)});
        complete();
    }

    // Reject crossed delimiters and incomplete abbreviations atomically.
    void token() {
        auto c=peek();
        if (whitespace(c)) { step(); return; }
        if (c==';' || (starts("#lang") && whitespace(peek(5))) ||
            starts("#!/") || starts("#! ")) { line(); return; }
        if (starts("#|")) { block_comment(); return; }
        if (starts("#;") || starts("#_")) { open(discard); skip(2); return; }
        bool brace=(c=='{' || c=='}') && quoted_tail(1);
        if (c==')' || c==']' || (c=='}' && !brace)) {
            if (stack.empty() || stack.back().close!=c) throw Invalid{};
            tree[stack.back().first].end=Id(tree.size());
            stack.pop_back();
            step();
            complete();
            return;
        }
        if (tree.size()>=1024u*1024) throw Invalid{};
        if (brace) {
            tree.push_back({input.substr(offset,1),pos,Kind::atom,Id(tree.size()+1)});
            step();
            complete();
        } else if (auto close=closing(c)) wrapper(Kind::list,1,close);
        else if (!abbreviation()) leaf();
    }

public:
    explicit Parser(View text):input(text) {}
    Tree run() {
        while (offset<input.size()) token();
        if (!stack.empty()) throw Invalid{};
        return std::move(tree);
    }
};
}

// Borrowed views stay valid only while the caller retains the source.
Tree read(View source) { return Parser(source).run(); }
}
