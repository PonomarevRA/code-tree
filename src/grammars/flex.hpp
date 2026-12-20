#pragma once
#include "grammars/common.hpp"

namespace ct::documents::formats {
// POSIX named classes such as [:digit:] contain their own closing
// bracket. Continue scanning until the outer class ends.
inline size_t flex_class(View line,size_t i) {
    if (line.substr(i,1)=="^") ++i;
    if (line.substr(i,1)=="]") ++i;
    while (i<line.size()) {
        char c=line[i++];
        if (c==']') return i;
        if (c=='\\') ++i;
        else if (c=='[' && line.substr(i,1)==":") i=through(line,i+1,":]");
    }
    throw Invalid{};
}

// Walk patterns once to determine their extent and again to report names
// in source order. Quotes, character classes and repeat counts are opaque.
inline size_t flex_pattern(View line,Rules* rules=nullptr,Id owner=missing) {
    size_t i=0;
    if (line.starts_with('<') && !line.starts_with("<<")) {
        size_t end=line.find('>');
        if (end==View::npos) throw Invalid{};
        for (i=1;i<end;) {
            size_t start=i;
            i=identifier(line,i,true);
            if (i==start) { ++i; continue; }
            auto name=line.substr(start,i-start);
            if (rules && name!="INITIAL")
                rules->names.use(owner,rules->lines.location(name),name,"flex-condition");
        }
        i=end+1;
    }
    while (i<line.size() && !space(line[i])) {
        char c=line[i++];
        if (c=='\\' && i<line.size()) ++i;
        else if (c=='"') i=quoted(line,i,c);
        else if (c=='[') i=flex_class(line,i);
        else if (c=='{' && rules) {
            auto end=identifier(line,i,true);
            if (end>i && line.substr(end,1)=="}") {
                auto name=line.substr(i,end-i);
                rules->names.use(owner,rules->lines.location(name),name,"flex-definition");
                i=end+1;
            }
        }
    }
    return i;
}

// Definition section names are unindented. An indented C line is inert.
inline void flex_definition(View line,Rules& rules) {
    if (line.starts_with("%x") || line.starts_with("%s")) {
        if (line.size()<3 || !space(line[2])) return;
        auto list=trim(line.substr(2));
        while (!list.empty()) {
            size_t n=identifier(list,0,true);
            if (!n) break;
            rules.declare(list.substr(0,n),"flex-condition","flex-condition");
            list=trim(list.substr(n));
        }
    } else {
        size_t n=identifier(line,0,true);
        if (!n || n==line.size() || !space(line[n])) return;
        auto name=line.substr(0,n);
        auto id=rules.declare(name,"flex-definition","flex-definition");
        flex_pattern(trim(line.substr(n)),&rules,id);
    }
}

// Handle both condition scopes and single-rule patterns. A scope has no
// action of its own, so the following lines still introduce separate rules.
inline void flex(const File& file,Output& out) {
    Rules rules(file,out);
    View text=file.text;
    bool patterns=false;
    std::vector<Id> scopes;
    size_t start=0,end=0;
    while (start<text.size()) {
        // Adjacent block comments can return to the same physical line.
        // Reuse its known end instead of scanning the suffix repeatedly.
        if (start>=end) end=std::min(text.find('\n',start),text.size());
        auto raw=text.substr(start,end-start);
        auto line=trim(raw);
        start=end+1;
        if (line.empty()) continue;
        size_t offset=line.data()-text.data();
        if (line.starts_with("/*")) start=through(text,offset+2,"*/");
        else if (line.starts_with("%{")) start=through(text,offset+2,"%}");
        else if (line.starts_with("%top{")) start=action(text,offset+5);
        else if (line.starts_with("%%")) {
            if (patterns) break;
            patterns=true;
        } else if (patterns && line.starts_with('}')) {
            if (scopes.empty()) throw Invalid{};
            scopes.pop_back();
        } else if (space(raw.front()) || line.starts_with("//")) continue;
        else if (!patterns) flex_definition(line,rules);
        else {
            auto n=flex_pattern(line);
            auto pattern=line.substr(0,n);
            auto body=trim(line.substr(n));
            bool group=pattern.starts_with('<') && pattern.ends_with(">{");
            bool separate=pattern.starts_with('<') && pattern.ends_with('>') && body=="{" &&
                          !pattern.ends_with("<<EOF>>");
            View kind="flex-rule";
            if (group || separate) kind="flex-scope";
            else if (pattern.ends_with("<<EOF>>")) kind="flex-eof-rule";
            auto parent=scopes.empty()?missing:scopes.back();
            auto id=rules.declare(pattern,kind,{},parent);
            flex_pattern(pattern,&rules,id);
            if (group || separate) {
                scopes.push_back(id);
                continue;
            }
            if (body.starts_with('{')) start=action(text,body.data()-text.data()+1);
        }
    }
    if (!patterns || !scopes.empty()) throw Invalid{};
    rules.finish("flex-grammar");
}
}
