#pragma once
#include "document_scope.hpp"

namespace ct::documents::formats {
// ASCII identifiers follow the individual dialect's hyphen rules. Keep
// non-ASCII bytes together and let Lines convert their columns to UTF-16.
inline bool initial(char c) {
    return (c>='a' && c<='z') || (c>='A' && c<='Z') || c=='_' || (unsigned char)c>=128;
}
// Return the first byte beyond an identifier, or the original offset.
inline size_t identifier(View text,size_t i,bool hyphens=false) {
    if (i>=text.size() || !initial(text[i])) return i;
    while (i<text.size() && word(text[i]) && (hyphens || text[i]!='-')) ++i;
    return i;
}

// Consume an opening delimiter's body without exposing strings or escapes
// to the grammar scanner. Reject incomplete spans rather than guessing.
inline size_t quoted(View text,size_t i,char end) {
    while (i<text.size()) {
        char c=text[i++];
        if (c==end) return i;
        if (c=='\\') ++i;
    }
    throw Invalid{};
}
// Skip up to and including a mandatory fixed marker.
inline size_t through(View text,size_t i,View marker) {
    auto end=text.find(marker,i);
    if (end==View::npos) throw Invalid{};
    return end+marker.size();
}

// Flex C actions and PEG action blocks may nest braces. Skip them as one
// region. No embedded code is evaluated or emitted as grammar references.
inline size_t action(View text,size_t i) {
    size_t depth=1;
    while (i<text.size()) {
        char c=text[i++];
        if (c=='\'' || c=='"' || c=='`') i=quoted(text,i,c);
        else if (c=='{') ++depth;
        else if (c=='}' && !--depth) return i;
        else if (c=='/' && text.substr(i,1)=="*") i=through(text,i+1,"*/");
        else if (c=='/' && text.substr(i,1)=="/") i=std::min(text.find('\n',i),text.size());
    }
    throw Invalid{};
}

// Anchor the grammar after declarations, since a rule can start at 1:1.
// References stay in the file namespace unless a concrete import says otherwise.
class Rules {
    struct Child { Id id; Pos pos; };
    std::vector<Child> children;
public:
    const File& file;
    Output& out;
    Lines lines;
    Scope names;
    Rules(const File& f,Output& o):file(f),out(o),lines(f.text),names(o,f.path) {}

    // Anonymous scanner patterns participate in containment only.
    Id declare(View name,View kind,View category="production",Id parent=missing) {
        if (name.size()>1024) throw Invalid{};
        auto pos=lines.location(name);
        Id id=out.node(pos,name,kind);
        if (!category.empty()) names.define(id,category,name);
        if (parent==missing) children.push_back({id,pos});
        else out.local_link(parent,id,pos,"contains");
        return id;
    }
    // Establish the root after every occupied coordinate is known.
    void finish(View kind) {
        auto anchor=out.anchor(kind);
        out.define(anchor,"includes:doc:"+file.path);
        for (auto child:children) out.local_link(anchor,child.id,child.pos,"contains");
        names.finish();
    }
};
}
