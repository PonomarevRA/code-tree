#pragma once
#include "native_diagnostic.hpp"
#include "facts.hpp"
#include "wire.hpp"
#include "business_psql.hpp"
#include <algorithm>
#include <unordered_map>
#include <unordered_set>

namespace ct::business {
using View=std::string_view;
using String=std::string;
using Names=std::unordered_set<String>;
constexpr size_t none=View::npos;
enum class Dialect { bsl,query,embedded,abap,sql,graphql };
struct Invalid {};

// Keep matching independent of the process locale. Russian uppercase letters
// occupy two consecutive UTF-8 ranges, with Ё outside the main interval.
inline String fold(View text) {
    String result(text);
    for (size_t i=0;i<result.size();++i) {
        auto c=static_cast<unsigned char>(result[i]);
        if (c>='A' && c<='Z') result[i]=char(c+32);
        if (c!=0xd0 || i+1==result.size()) continue;
        auto b=static_cast<unsigned char>(result[i+1]);
        if (b==0x81) { result[i]=char(0xd1); result[i+1]=char(0x91); }
        else if (b>=0x90 && b<=0x9f) result[i+1]=char(b+32);
        else if (b>=0xa0 && b<=0xaf) { result[i]=char(0xd1); result[i+1]=char(b-32); }
        ++i;
    }
    return result;
}

inline bool letter(unsigned char c) {
    return (c>='a' && c<='z') || (c>='A' && c<='Z') || c=='_' || c>=128;
}
inline bool part(char c) { return letter(c) || (c>='0' && c<='9'); }

struct Token {
    View raw;
    String key;
    Id line,column;
    bool word=false,literal=false;
    size_t close=none;
};

// Tokens borrow a single file. Literal contents are inaccessible via at().
// Specialized syntax can inspect a static ABAP function name or BSL query.
class Tokens {
    View source;
    Dialect mode;
    size_t pos=0;
    Id line,column;
    bool sqlscript=false;
    Psql psql;
    std::vector<size_t> reconnects;
    std::vector<size_t> database_changes;
    std::vector<size_t> client_statements;
    std::vector<Token> items;
    std::vector<size_t> stack;

    bool starts(View s) const { return source.substr(pos).starts_with(s); }
    char ch() const { return pos<source.size() ? source[pos] : 0; }

    // Physical coordinates count UTF-16 units and treat CRLF as one newline.
    void step() {
        if (pos>=source.size()) throw Invalid{};
        unsigned char c=source[pos++];
        if (c=='\n' || c=='\r') {
            if (c=='\r' && ch()=='\n') ++pos;
            ++line;
            column=1;
        } else if ((c&192)!=128) column+=1+(c>=240);
    }
    void advance(size_t n) { while (n--) step(); }

    // Discard comments and compiler directives before testing delimiters.
    bool trivia() {
        // In GraphQL commas are ignored tokens, even between spread and name.
        if ((unsigned char)ch()<=32 || (mode==Dialect::graphql && ch()==',')) {
            step();
            return true;
        }
        bool bsl=mode==Dialect::bsl || mode==Dialect::query || mode==Dialect::embedded;
        if ((bsl && (starts("//") || ch()=='#')) ||
            ((mode==Dialect::sql || sqlscript) && starts("--")) ||
            (mode==Dialect::graphql && ch()=='#') ||
            (mode==Dialect::abap && ((!sqlscript && ch()=='"') || (ch()=='*' && column==1)))) {
            while (ch() && ch()!='\r' && ch()!='\n') step();
            return true;
        }
        // AMDP bodies use SQLScript comment rules until ENDMETHOD.
        if ((mode!=Dialect::sql && !sqlscript) || !starts("/*")) return false;
        size_t depth=1;
        advance(2);
        while (depth) {
            if (starts("/*")) { ++depth; advance(2); }
            else if (starts("*/")) { --depth; advance(2); }
            else step();
        }
        return true;
    }

    // Strings inside a multiline BSL query have their delimiters doubled.
    // GraphQL supports triple quotes. ABAP templates stay opaque.
    void quoted(View marker,bool escaped=false) {
        Id row=line,col=column;
        advance(marker.size());
        while (pos<source.size()) {
            if (starts(marker)) {
                advance(marker.size());
                if (mode==Dialect::graphql || !starts(marker)) return;
                advance(marker.size());
            } else {
                if (ch()=='\\' && (mode==Dialect::graphql || escaped)) step();
                step();
            }
        }
        throw SourceFailure("UNTERMINATED_LITERAL",row,col);
    }

    // ABAP templates can contain expressions with nested templates and quotes.
    // Treat the entire construct as opaque, including expression bodies.
    void abap_template(unsigned depth=0) {
        if (depth>64) throw Invalid{};
        step();
        bool expression=false;
        while (pos<source.size()) {
            if (ch()=='\\') { step(); step(); continue; }
            if (ch()=='|') {
                if (!expression) { step(); return; }
                abap_template(depth+1);
                continue;
            }
            if (expression && (ch()=='\'' || ch()=='`')) {
                quoted(source.substr(pos,1));
                continue;
            }
            if (ch()=='{') expression=true;
            if (ch()=='}') expression=false;
            step();
        }
        throw Invalid{};
    }

    // Dollar-quoted SQL bodies are opaque, including any apparent DDL inside.
    bool dollar() {
        size_t end=pos+1;
        while (end<source.size() && part(source[end])) ++end;
        if (end==source.size() || source[end]!='$') return false;
        if (end-pos>128) throw Invalid{};
        auto marker=source.substr(pos,end+1-pos);
        advance(marker.size());
        while (!starts(marker)) step();
        advance(marker.size());
        return true;
    }

    // Pair groups once. Unbalanced input must not shift call ownership.
    void add(Token token) {
        if (items.size()>=1024*1024) throw Invalid{};
        auto& k=token.key;
        if (k=="(" || k=="[" || k=="{") stack.push_back(items.size());
        if (k==")" || k=="]" || k=="}") {
            if (stack.empty()) throw SourceFailure("UNMATCHED_DELIMITER",token.line,token.column);
            auto& head=items[stack.back()];
            if ((k==")" && head.key!="(") || (k=="]" && head.key!="[") ||
                (k=="}" && head.key!="{")) throw SourceFailure("UNMATCHED_DELIMITER",token.line,token.column);
            head.close=items.size();
            stack.pop_back();
        }
        items.push_back(std::move(token));
    }

    // During the psql probe consume lexical regions but never emit facts
    // or validate brackets in a branch whose reachability is not yet known.
    void token(bool probe=false) {
        if (trivia()) return;
        if (mode==Dialect::sql && ch()=='\\') {
            // Only a connection change between the two statements affects a
            // local binding. Keep token boundaries even for consumed commands.
            if (!probe && (psql.active() || psql.uncertain()) &&
                pos+1<source.size() && source[pos+1]=='c') {
                auto command=source.substr(pos+1);
                command=command.substr(0,command.find_first_of(" \t\r\n\\"));
                if (command=="c" || command=="connect") {
                    reconnects.push_back(items.size());
                    auto arg=source.substr(pos+1+command.size());
                    arg=arg.substr(0,arg.find_first_of("\r\n\\"));
                    auto first=arg.find_first_not_of(" \t");
                    if (first!=View::npos && (arg[first]!='-' ||
                        (first+1<arg.size() && arg[first+1]!=' ' && arg[first+1]!='\t')))
                        database_changes.push_back(items.size());
                }
            }
            size_t bytes=psql.command(source.substr(pos),probe);
            if (!bytes && !probe && (items.empty() || items.back().key==";")) {
                bytes=psql.standalone(source.substr(pos));
                if (bytes) client_statements.push_back(items.size());
            }
            if (psql.depth()>256) throw Invalid{};
            if (bytes) {
                if (psql.boundary() && stack.empty() && !items.empty() && items.back().key!=";")
                    add({";",";",line,column});
                advance(bytes);
                return;
            }
        }
        size_t start=pos;
        Token t{{},{},line,column};
        if (letter(ch())) {
            while (part(ch())) step();
            if (pos-start>4096) throw Invalid{};
            t.word=true;
        } else if (ch()=='$' && mode==Dialect::sql && dollar()) t.literal=true;
        else if (mode==Dialect::abap && ch()=='|') { abap_template(); t.literal=true; }
        else if (ch()=='"' || ch()=='\'' || ch()=='`') {
            size_t width=1;
            if (mode==Dialect::graphql && starts("\"\"\"")) width=3;
            if (mode==Dialect::embedded && starts("\"\"")) width=2;
            bool escaped=mode==Dialect::sql && pos && (source[pos-1]=='E' || source[pos-1]=='e');
            quoted(source.substr(pos,width),escaped);
            t.literal=true;
        } else if (ch()>='0' && ch()<='9') {
            while (part(ch())) step();
            t.literal=true;
        } else if (starts("...")) advance(3);
        else if (starts("->") || starts("=>") || starts("::")) advance(2);
        else step();
        if (probe) return;
        // Skip brackets and DDL in inactive branches only after recognizing
        // opaque SQL strings, comments and dollar-quoted procedure bodies.
        // A dynamic guard around SQL cannot prove which facts are valid.
        // Unknown branches with only meta-commands produce no SQL tokens.
        if (psql.uncertain()) throw Invalid{};
        if (!psql.active()) return;
        t.raw=source.substr(start,pos-start);
        if (!t.literal) t.key=mode==Dialect::graphql ? String(t.raw) : fold(t.raw);
        if (mode==Dialect::abap && t.word) {
            if (t.key=="sqlscript" && !items.empty() && items.back().key=="language") sqlscript=true;
            if (t.key=="endmethod") sqlscript=false;
        }
        add(std::move(t));
    }
public:
    Tokens(View input,Dialect kind,Id row=1,Id col=1)
        :source(input),mode(kind),line(row),column(col) {
        // A nested literal can switch on psql semantics under an earlier
        // dynamic guard. Look ahead only on candidates, up to that literal.
        if (kind==Dialect::sql && input.find("\\if")!=none) {
            while (pos<source.size() && !psql.has_literal()) token(true);
            pos=0;
            line=row;
            column=col;
        }
        while (pos<source.size()) token();
        if (psql.nested()) throw SourceFailure("PSQL_UNCLOSED_IF",line,column);
        if (!stack.empty()) {
            const auto& open=items[stack.back()];
            throw SourceFailure("UNMATCHED_DELIMITER",open.line,open.column);
        }
    }
    bool same_session(size_t start,size_t at) const {
        auto next=std::upper_bound(reconnects.begin(),reconnects.end(),start);
        return next==reconnects.end() || *next>at;
    }
    // A reconnect using the prior database name still loses temporary tables.
    bool same_database(size_t start,size_t at) const {
        auto next=std::upper_bound(database_changes.begin(),database_changes.end(),start);
        return next==database_changes.end() || *next>at;
    }
    // A query directly following a client command has its own signature family.
    bool follows_client(size_t index) const {
        return std::binary_search(client_statements.begin(),client_statements.end(),index);
    }
    size_t size() const { return items.size(); }
    const Token& operator[](size_t i) const { return items.at(i); }
    bool word(size_t i) const { return i<size() && items[i].word; }
    bool literal(size_t i) const { return i<size() && items[i].literal; }
    View at(size_t i) const { return i<size() ? View(items[i].key) : View{}; }
    size_t next(size_t i) const { return i<size() && items[i].close!=none ? items[i].close+1 : i+1; }

    // Find a separator at the current level, never in a nested argument list.
    size_t until(size_t i,View separator) const {
        while (i<size() && at(i)!=separator) i=next(i);
        return i;
    }

    // Count top-level parameters, optionally discounting default values.
    Id arity(size_t open,bool required=false) const {
        size_t end=items.at(open).close;
        if (end==none) throw Invalid{};
        if (open+1==end) return 0;
        Id total=1;
        bool optional=false;
        for (size_t j=open+1;j<end;j=next(j)) {
            if (at(j)==",") { ++total; optional=false; }
            if (required && !optional && at(j)=="=") { --total; optional=true; }
        }
        return total;
    }
};

// Emit the shared resolver wire format. All references, including missing
// exports, participate in invalidation on later PUT and DEL frames.
class Output {
    const File& file;
    String provider;
    Writer defs,refs;
    Facts facts;
    Names provides,needs;
    size_t budget=32*1024*1024;

    void charge(size_t bytes) {
        if (bytes>budget) throw Invalid{};
        budget-=bytes;
    }
public:
    Output(const File& f,String language):file(f),provider(std::move(language)) {}

    const String& path() const { return file.path; }

    // Anchor every declaration at a unique physical position.
    Id node(const Token& t,View name,View kind,View signature={}) {
        if (signature.empty()) signature=name;
        charge(name.size()+signature.size()+file.path.size()+96);
        Id id=Id(facts.nodes.size());
        facts.nodes.push_back({file.path,t.line,t.column,String(name),String(kind),String(signature),provider});
        return id;
    }

    // A single table may have separate read and write keys for the same ID.
    void declare(Id id,const String& key,Id low=0,Id high=0) {
        charge(key.size()+16);
        provides.insert(key);
        defs.number(id);
        defs.text(key);
        defs.number(low);
        defs.number(high);
    }

    // Missing targets still retain their call position for a later update.
    void site(Id caller,const Token& t,View name,const String& key,Id arity=0) {
        charge(name.size()+key.size()+24);
        if (!key.empty()) needs.insert(key);
        refs.number(caller);
        refs.number(t.line);
        refs.number(t.column);
        refs.text(name);
        refs.text(key);
        refs.number(arity);
    }

    // Keep output deterministic regardless of hash table iteration order.
    Facts finish() {
        facts.declarations=std::move(defs.data);
        facts.references=std::move(refs.data);
        facts.provides.assign(provides.begin(),provides.end());
        facts.requires_keys.assign(needs.begin(),needs.end());
        std::sort(facts.provides.begin(),facts.provides.end());
        std::sort(facts.requires_keys.begin(),facts.requires_keys.end());
        return std::move(facts);
    }
};
}
