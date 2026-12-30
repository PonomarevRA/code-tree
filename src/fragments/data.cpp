#include "fragments/parse.hpp"
#include "business_tokens.hpp"
#include "native_diagnostic.hpp"

namespace ct::fragments {
namespace {
using business::Invalid;
using business::Tokens;
using View=std::string_view;

// Tokens borrow the decoded fragment. Only their raw spelling, never the
// lexer's temporary folded key, may outlive the parser.
void emit(Writer& out,View text,View kind,View name) {
    out.add(kind,name,size_t(name.data()-text.data()));
}

// Each parenthesized query inherits visible CTE names, but has its own
// FROM list and may shadow a name until its closing parenthesis.
struct SqlScope {
    bool statement=false,sources=false;
    business::Names aliases;
};

// Recognize WITH name [(columns)] AS (query) before visiting the body.
// Recursive references must see their own name.
bool cte(const Tokens& ts,size_t i) {
    if (!ts.word(i)) return false;
    size_t j=i+1;
    if (ts.at(j)=="(") j=ts.next(j);
    if (ts.at(j)!="as") return false;
    ++j;
    if (ts.at(j)=="not") ++j;
    if (ts.at(j)=="materialized") ++j;
    return ts.at(j)=="(";
}

// A qualified name must be contiguous. Joining tokens across a comment
// would put comment contents in the label and break the source span.
size_t relation(const Tokens& ts,size_t i,View text,Writer& out,View kind,
                const std::vector<SqlScope>& scopes) {
    if (ts.at(i)=="only" || ts.at(i)=="lateral") ++i;
    if (ts.at(i)=="(" || ts.at(i)=="[" || ts.literal(i)) return i;
    if (!ts.word(i) || ts.at(i)=="where" || ts.at(i)=="join") throw Invalid{};
    const auto start=i;
    auto name=ts[i].raw;
    while (ts.at(i+1)==".") {
        if (!ts.word(i+2)) throw Invalid{};
        const auto dot=ts[i+1].raw.data();
        if (name.data()+name.size()!=dot || dot+1!=ts[i+2].raw.data()) throw Invalid{};
        i+=2;
        name=View(name.data(),name.size()+1+ts[i].raw.size());
    }
    if (kind.empty()) {
        if (start==i) {
            for (const auto& scope:scopes)
                if (scope.aliases.contains(ts[i].key)) return i+1;
        }
        kind=ts.at(i+1)=="(" ? "sql:function" : "sql:table";
    }
    emit(out,text,kind,name);
    return i+1;
}

// Track FROM lists independently inside subqueries. Parenthesized expressions
// such as EXTRACT(year FROM date) have no statement and cannot start a list.
void sql(View text,Writer& out) {
    Tokens ts(text,business::Dialect::sql);
    std::vector<SqlScope> scopes(1);
    for (size_t i=0;i<ts.size() && out.valid;) {
        View k=ts.at(i);
        // Outside a literal, a hash could start a MySQL line comment or
        // a SQL Server temporary name. Abstain on this dialect ambiguity.
        if (k=="#") throw Invalid{};
        if (k=="[") { i=ts.next(i); continue; }
        if (k=="(" || k=="{") {
            if (scopes.size()>=64) throw Invalid{};
            scopes.emplace_back();
            ++i;
            continue;
        }
        if (k==")" || k=="]" || k=="}") {
            scopes.pop_back();
            ++i;
            continue;
        }
        auto& scope=scopes.back();
        if (k==";") scope={};
        if (!scope.statement && (k=="with" || (k=="," && !scope.aliases.empty()))) {
            ++i;
            if (k=="with" && ts.at(i)=="recursive") ++i;
            if (cte(ts,i)) {
                scope.aliases.insert(ts[i].key);
                emit(out,text,"sql:cte",ts[i].raw);
                ++i;
            }
            continue;
        }
        bool transaction=k=="begin" || k=="commit" || k=="rollback" || k=="vacuum";
        bool command=transaction || k=="attach" || k=="pragma" || k=="replace" ||
                     k=="select" || k=="insert" || k=="delete" || k=="merge" ||
                     k=="update" || k=="truncate" || k=="create" || k=="drop" || k=="alter";
        if (command && (!scope.statement || k=="select")) {
            if (!transaction && (i+1==ts.size() || ts.at(i+1)==";" ||
                                 (k=="select" && ts.at(i+1)=="from")))
                throw Invalid{};
            emit(out,text,"sql:statement",ts[i].raw);
            scope.statement=true;
            scope.sources=false;
            if (k=="update" || k=="truncate") {
                i=relation(ts,i+1+(ts.at(i+1)=="table"),text,out,"sql:table",scopes);
                continue;
            }
        }
        if (!scope.statement) { ++i; continue; }
        if (k=="where" || k=="group" || k=="having" || k=="order" || k=="limit" ||
            k=="returning" || k=="union" || k=="set") scope.sources=false;
        View prev=i?ts.at(i-1):View{};
        // IS [NOT] DISTINCT FROM compares expressions, including in the
        // projection before the query's real FROM clause.
        bool from=k=="from" && prev!="distinct";
        if (from) scope.sources=true;
        bool source=from || k=="join" || (k=="," && scope.sources);
        bool ddl=prev=="create" || prev=="drop" || prev=="alter" ||
                 (prev=="virtual" && i>=2 && ts.at(i-2)=="create");
        bool target=k=="into" || (ddl && (k=="table" || k=="view"));
        if (source || target) {
            ++i;
            if (target && ts.at(i)=="if") {
                ++i;
                if (ts.at(i)=="not") ++i;
                if (ts.at(i)!="exists") throw Invalid{};
                ++i;
            }
            View kind;
            if (target) kind=k=="view"?"sql:view":"sql:table";
            i=relation(ts,i,text,out,kind,scopes);
        } else ++i;
    }
}

// Skip directives and their balanced arguments, including input objects.
// Names inside argument lists can be enum values and must remain private.
size_t directives(const Tokens& ts,size_t i) {
    while (ts.at(i)=="@") {
        if (!ts.word(i+1)) throw Invalid{};
        i+=2;
        if (ts.at(i)=="(") i=ts.next(i);
    }
    return i;
}

// Walk a selection set without descending into values. Aliases are response
// keys, so the published position always points at the selected field.
size_t selection(const Tokens& ts,size_t i,View text,Writer& out,unsigned depth) {
    if (depth>=64 || ts.at(i)!="{" || ts.at(i+1)=="}") throw Invalid{};
    ++i;
    while (i<ts.size() && ts.at(i)!="}") {
        if (ts.at(i)=="...") {
            ++i;
            if (ts.word(i) && ts.at(i)!="on") {
                emit(out,text,"graphql:spread",ts[i].raw);
                i=directives(ts,i+1);
                continue;
            }
            if (ts.at(i)=="on") {
                if (!ts.word(i+1)) throw Invalid{};
                i+=2;
            }
            i=directives(ts,i);
        } else {
            if (!ts.word(i)) throw Invalid{};
            if (ts.at(i+1)==":") i+=2;
            if (!ts.word(i)) throw Invalid{};
            emit(out,text,"graphql:field",ts[i].raw);
            ++i;
            if (ts.at(i)=="(") i=ts.next(i);
            i=directives(ts,i);
            if (ts.at(i)!="{") continue;
        }
        i=selection(ts,i,text,out,depth+1);
    }
    if (ts.at(i)!="}") throw Invalid{};
    return i+1;
}

// Parse executable definitions only. Schema and variable declarations
// never contribute fields to a selection set.
void graphql(View text,Writer& out) {
    Tokens ts(text,business::Dialect::graphql);
    for (size_t i=0;i<ts.size() && out.valid;) {
        auto k=ts.at(i);
        if (k=="fragment") {
            if (!ts.word(i+1) || ts.at(i+2)!="on" || !ts.word(i+3)) throw Invalid{};
            emit(out,text,"graphql:fragment",ts[i+1].raw);
            i=directives(ts,i+4);
        } else if (k=="query" || k=="mutation" || k=="subscription") {
            if (ts.word(i+1)) ++i;
            emit(out,text,"graphql:operation",ts[i].raw);
            ++i;
            if (ts.at(i)=="(") i=ts.next(i);
            i=directives(ts,i);
        }
        i=selection(ts,i,text,out,0);
    }
}

// The expression dialects share paths and calls, but have different
// reserved words, variable prefixes and literal delimiters.
struct Expression {
    View language,text;
    Writer& out;
    size_t pos=0;
    bool needs_operand=true;
    char peek() const { return pos<text.size()?text[pos]:'\0'; }

    // Consume one value without ever retaining its bytes. Regex character
    // classes in JSONata may contain an unescaped slash.
    void literal(char quote) {
        bool in_class=false;
        while (pos<text.size()) {
            char c=text[pos++];
            if (c=='\\') {
                if (pos==text.size()) throw Invalid{};
                ++pos;
                continue;
            }
            if (quote=='/') {
                if (c=='[') in_class=true;
                if (c==']') in_class=false;
            }
            if (c==quote && !in_class) {
                if (quote=='/') while (peek()=='i' || peek()=='m') ++pos;
                return;
            }
        }
        throw Invalid{};
    }

    // Skip whitespace and recognized comments, including those between
    // the function name and its opening parenthesis.
    void trivia() {
        while (pos<text.size()) {
            if ((unsigned char)peek()<=32) { ++pos; continue; }
            if (language=="dynamic-linq" && text.substr(pos).starts_with("//")) {
                while (pos<text.size() && peek()!='\n' && peek()!='\r') ++pos;
                continue;
            }
            if (!text.substr(pos).starts_with("/*")) return;
            if (language=="jmespath") throw Invalid{};
            auto end=text.find("*/",pos+2);
            if (end==View::npos) throw Invalid{};
            pos=end+2;
        }
    }

    // Report names and calls only. Parameters, logical operators, keywords
    // and constructed object keys do not read an input field.
    void identifier(size_t start) {
        while (business::part(peek())) ++pos;
        auto name=text.substr(start,pos-start);
        trivia();
        bool call=peek()=='(';
        needs_operand=false;
        if (language=="dynamic-linq") {
            static const business::Names operators{"and","or","not","in","mod","eq","ne","lt","le","gt","ge"};
            static const business::Names reserved{"new","it","parent","root","true","false",
                "null","asc","desc","ascending","descending"};
            auto key=business::fold(name);
            if (key=="as") {
                if (!business::letter(peek())) throw Invalid{};
                while (business::part(peek())) ++pos;
                return;
            }
            if (operators.contains(key)) { needs_operand=true; return; }
            if (reserved.contains(key)) return;
            emit(out,text,call?"dynamic-linq:function":"dynamic-linq:field",name);
        } else if (language=="jsonata") {
            if (name=="and" || name=="or" || name=="in") {
                needs_operand=true;
                return;
            }
            if (name=="true" || name=="false" || name=="null" || name=="function") return;
            if (name.starts_with('$') && !call) return;
            emit(out,text,call?"jsonata:function":"jsonata:field",name);
        } else if (peek()!=':') {
            emit(out,text,call?"jmespath:function":"jmespath:field",name);
        }
    }

    // Keep grouping bounded and reject unfinished literals or mismatched
    // delimiters even if earlier fields have already been found.
    void run() {
        std::vector<char> closing;
        while (out.valid) {
            trivia();
            if (pos==text.size()) break;
            size_t start=pos;
            char c=text[pos++];
            if (c=='"' || c=='\'' || c=='`' || (language=="jsonata" && needs_operand && c=='/')) {
                literal(c);
                needs_operand=false;
            } else if (business::letter(c) || (language=="jsonata" && c=='$')) {
                identifier(start);
            } else if (c>='0' && c<='9') {
                while (business::part(peek())) ++pos;
                needs_operand=false;
            } else if (c=='(' || c=='[' || c=='{') {
                if (closing.size()>=64) throw Invalid{};
                if (c=='(') closing.push_back(')');
                if (c=='[') closing.push_back(']');
                if (c=='{') closing.push_back('}');
                needs_operand=true;
            } else if (c==')' || c==']' || c=='}') {
                if (closing.empty() || c!=closing.back()) throw Invalid{};
                closing.pop_back();
                needs_operand=false;
            } else {
                // A wildcard can complete a path. A multiplication operator
                // still needs an operand on its right.
                bool wildcard=c=='*' && language!="dynamic-linq" && needs_operand;
                needs_operand=!wildcard && c!='@';
            }
        }
        if (!closing.empty() || needs_operand) throw Invalid{};
    }
};
}

// Extract structural facts from a bounded decoded literal. A syntax failure
// invalidates the entire writer, including previously recognized occurrences.
void parse_data(View language,View text,Writer& out) {
    if (text.size()>16384 || text.find('\0')!=View::npos) return out.invalid();
    try {
        if (language=="sql") sql(text,out);
        else if (language=="graphql") graphql(text,out);
        else if (language=="dynamic-linq" || language=="jmespath" || language=="jsonata")
            Expression{language,text,out}.run();
        else out.invalid();
    } catch (const SourceFailure&) {
        // Token coordinates belong to the decoded literal. Discard only its
        // facts so an incomplete query cannot reject the host or end the stream.
        out.invalid();
    } catch (const Invalid&) {
        out.invalid();
    }
}
}
