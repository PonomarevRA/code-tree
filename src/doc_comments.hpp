#pragma once
#include "snapshot.hpp"
#include <initializer_list>

namespace ct::doc {
// Select once per file. A minus, apostrophe or percent sign can be an
// operator in another host language, so extra markers require a known dialect.
struct Style {
    Text marker;
    bool xml=false,annotation=false,attribute=false,rust=false,abap=false;
};

inline Style style(Text language) {
    auto one=[&](std::initializer_list<Text> names) {
        for (auto name:names) if (language==name) return true;
        return false;
    };
    Style result;
    if (one({"sql","lua","vhdl"})) result.marker="--";
    else if (one({"lisp","clojure","racket","scheme","assembly","llvm","pio"})) result.marker=";";
    else if (language=="wat") result.marker=";;";
    else if (one({"tex","matlab","erlang","bibtex"})) result.marker="%";
    else if (one({"vbnet","vba"})) result.marker="'";
    else if (language=="abap") result.abap=true;
    else if (one({"ant","msbuild","markup","xslt","markdown"})) result.xml=true;
    else if (one({"jinja","twig"})) result.marker="{#";
    else if (language=="r") result.marker="#";
    result.annotation=one({"java","kotlin","scala","python","typescript","javascript","swift","groovy","dart"});
    result.attribute=language=="csharp";
    result.rust=language=="rust";
    return result;
}

// Accept only an entire annotation line. Never absorb code, assignments
// or a quoted argument into the text associated with the next declaration.
inline bool decoration(Text line,const Style& syntax) {
    if (line.empty() || line.size()>1024) return false;
    if (syntax.rust && line.starts_with("#[") && line.ends_with(']')) line.remove_prefix(1);
    else if (syntax.annotation && line.starts_with('@')) line.remove_prefix(1);
    else if (!syntax.attribute || !line.starts_with('[') || !line.ends_with(']')) return false;
    if (line.starts_with('[')) {
        if (line.size()<3 || !line.ends_with(']')) return false;
        line.remove_prefix(1);
        line.remove_suffix(1);
    }
    auto end=line.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_0123456789.");
    if (end==0 || line.empty()) return false;
    if (end==Text::npos) return true;
    line.remove_prefix(end);
    if (!line.starts_with('(') || !line.ends_with(')')) return false;
    char quote=0;
    unsigned depth=0;
    for (size_t i=0;i<line.size();++i) {
        char c=line[i];
        if (quote) {
            if (c=='\\') ++i;
            else if (c==quote) quote=0;
        } else if (c=='"' || c=='\'') quote=c;
        else if (c=='(') ++depth;
        else if (c==')') {
            if (!depth) return false;
            --depth;
            if (!depth && i+1!=line.size()) return false;
        } else if (c==';' || c=='{' || c=='}') return false;
    }
    return !depth && !quote;
}
}
