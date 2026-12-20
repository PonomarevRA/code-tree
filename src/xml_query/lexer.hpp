#pragma once
#include "document_scope.hpp"

namespace ct::documents::xmlq {
// Keep names as spans in the original text, including their namespace prefix.
inline bool initial(char c) {
    return word(c) && !(c>='0' && c<='9') && c!='-';
}
// Read at most one colon and leave axis delimiters for the expression scan.
inline size_t name_end(View s,size_t i) {
    if (i==s.size() || !initial(s[i])) return i;
    for (unsigned part=0;part<2;++part) {
        while (i<s.size() && (word(s[i]) || s[i]=='.')) ++i;
        if (part || i+1>=s.size() || s[i]!=':' || !initial(s[i+1])) break;
        ++i;
    }
    return i;
}

// XML instructions are never executed. Skip non-element content and reject
// declarations such as DOCTYPE, including external and internal entities.
inline size_t markup(View s,size_t i) {
    View rest=s.substr(i),end;
    if (rest.starts_with("<!--")) end="-->";
    else if (rest.starts_with("<![CDATA[")) end="]]>";
    else if (rest.starts_with("<?")) end="?>";
    else if (rest.starts_with("<!")) throw Invalid{};
    else return i;
    auto j=s.find(end,i+2);
    if (j==View::npos) throw Invalid{};
    return j+end.size();
}

struct Tag {
    View name;
    bool close=false,empty=false;
    std::vector<std::pair<View,View>> attributes;

    View get(View key) const {
        for (auto [k,v]:attributes) if (key==k) return trim(v);
        return {};
    }
    // Consume one element boundary. Greater-than signs inside attributes
    // are ordinary data, even when the value is an XPath comparison.
    Tag(View s,size_t& i) {
        ++i;
        if (i<s.size() && s[i]=='/') { close=true; ++i; }
        auto end=name_end(s,i);
        if (i==end) throw Invalid{};
        name=s.substr(i,end-i);
        i=end;
        auto skip=[&] { while (i<s.size() && space(s[i])) ++i; };
        while (i<s.size()) {
            skip();
            if (i<s.size() && s[i]=='>') { ++i; return; }
            if (close) throw Invalid{};
            if (s.substr(i,2)=="/>") { i+=2; empty=true; return; }
            end=name_end(s,i);
            if (i==end || attributes.size()>=512) throw Invalid{};
            auto key=s.substr(i,end-i);
            i=end;
            skip();
            if (i==s.size() || s[i++]!='=') throw Invalid{};
            skip();
            if (i==s.size() || (s[i]!='"' && s[i]!=39)) throw Invalid{};
            end=s.find(s[i],i+1);
            if (end==View::npos) throw Invalid{};
            attributes.emplace_back(key,s.substr(i+1,end-i-1));
            i=end+1;
        }
        throw Invalid{};
    }
};

struct Token {
    View text;
    size_t next;
    bool literal;
    bool name() const { return !literal && initial(text.front()); }
};

// Group boundaries permit argument and binding scans to skip whole nested
// expressions. Every emitted span refers to the original UTF-8 input.
class Tokens {
    std::vector<Token> list;

    // An expression has a hard token budget independent of the file size.
    void push(View value,bool literal=false) {
        if (list.size()>=524288) throw Invalid{};
        list.push_back({value,list.size()+1,literal});
    }
    // XQuery comments nest and string quotes escape by doubling.
    static size_t comment(View s,size_t i) {
        unsigned depth=1;
        for (i+=2;i+1<s.size();++i) {
            auto pair=s.substr(i,2);
            if (pair=="(:") { ++depth; ++i; }
            else if (pair==":)") {
                if (!--depth) return i+2;
                ++i;
            }
        }
        throw Invalid{};
    }
    // Preserve quote delimiters for extracting literal module locations.
    void string_literal(View s,size_t& i,View delimiter) {
        size_t start=i;
        i+=delimiter.size();
        for (;;) {
            i=s.find(delimiter,i);
            if (i==View::npos) throw Invalid{};
            i+=delimiter.size();
            if (s.substr(i,delimiter.size())!=delimiter) break;
            i+=delimiter.size();
        }
        push(s.substr(start,i-start),true);
    }

    // In literal XML, only enclosed expressions contribute XPath references.
    // Attribute templates and XQuery constructor text escape braces in pairs.
    void enclosed(View s,size_t& i,unsigned depth) {
        if (s.substr(i,2)=="{{" || s.substr(i,2)=="}}") i+=2;
        else if (s[i]=='{') group(s,i,depth);
        else ++i;
    }
    // Literal nested elements are markup, never variable or function names.
    void constructor(View s,size_t& i,unsigned depth) {
        if (depth>128) throw Invalid{};
        Tag start(s,i);
        if (start.close) throw Invalid{};
        for (auto [key,v]:start.attributes)
            for (size_t j=0;j<v.size();) enclosed(v,j,depth);
        if (start.empty) return;
        while (i<s.size()) {
            if (s[i]!='<') { enclosed(s,i,depth); continue; }
            auto end=markup(s,i);
            if (end>i) { i=end; continue; }
            if (s.substr(i,2)=="</") {
                if (Tag(s,i).name!=start.name) throw Invalid{};
                return;
            }
            constructor(s,i,depth+1);
        }
        throw Invalid{};
    }
    // Store a jump to the first token after the matching delimiter.
    void group(View s,size_t& i,unsigned depth) {
        if (depth>128) throw Invalid{};
        size_t open=list.size();
        char close=s[i]=='('?')':s[i]=='['?']':'}';
        push(s.substr(i++,1));
        scan(s,i,depth+1,close);
        list[open].next=list.size();
    }
    // Consume a query or a balanced group. Fail the whole file on truncation.
    void scan(View s,size_t& i,unsigned depth,char close) {
        while (i<s.size()) {
            auto c=s[i];
            if (space(c)) { ++i; continue; }
            if (s.substr(i,2)=="(:") { i=comment(s,i); continue; }
            if (c==39 || c=='"') { string_literal(s,i,s.substr(i,1)); continue; }
            if (s.substr(i,6)=="&quot;" || s.substr(i,6)=="&apos;") {
                string_literal(s,i,s.substr(i,6));
                continue;
            }
            if (c=='(' || c=='[' || c=='{') { group(s,i,depth); continue; }
            if (c==')' || c==']' || c=='}') {
                if (c!=close) throw Invalid{};
                push(s.substr(i++,1));
                return;
            }
            if (c=='<') {
                auto end=markup(s,i);
                if (end!=i) { i=end; continue; }
                if (i+1<s.size() && initial(s[i+1]) &&
                    (list.empty() || list.back().text=="return" || list.back().text=="then" ||
                     list.back().text=="else" || View("{(,;=").find(list.back().text)!=View::npos)) {
                    // Even a constructor with no enclosed expressions is one argument.
                    auto open=list.size();
                    push(s.substr(i,1));
                    constructor(s,i,depth+1);
                    push(s.substr(i-1,1));
                    list[open].next=list.size();
                    continue;
                }
            }
            size_t stop=std::max(name_end(s,i),i+1);
            push(s.substr(i,stop-i));
            i=stop;
        }
        if (close) throw Invalid{};
    }
public:
    explicit Tokens(View source,bool attribute=false) {
        size_t i=0;
        if (!attribute) scan(source,i,0,0);
        else while (i<source.size()) enclosed(source,i,0);
    }
    size_t size() const { return list.size(); }
    const Token& operator[](size_t i) const { return list.at(i); }
    View at(size_t i) const { return i<size()?list[i].text:View{}; }

    // Count only outer commas. The same convention applies to declarations.
    size_t arity(size_t i) const {
        auto end=list[i].next-1;
        size_t count=end>i+1;
        for (++i;i<end;i=list[i].next) count+=at(i)==",";
        return count;
    }
};
}
