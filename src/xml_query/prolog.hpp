#pragma once
#include "lexer.hpp"

namespace ct::documents::xmlq {
// Accept an internal subset as text only. Neither the entity values nor
// SYSTEM paths become XML tokens. External document subsets stay unsupported.
inline View doctype(View s,size_t& i) {
    i+=9; // <!DOCTYPE
    if (i>=s.size() || !space(s[i])) throw Invalid{};
    while (i<s.size() && space(s[i])) ++i;
    auto end=name_end(s,i);
    if (end==i) throw Invalid{};
    View root=s.substr(i,end-i);
    i=end;
    while (i<s.size() && space(s[i])) ++i;
    if (i==s.size() || s[i++]!='[') throw Invalid{};
    while (i<s.size()) {
        if (space(s[i])) { ++i; continue; }
        if (s[i]==']') {
            ++i;
            while (i<s.size() && space(s[i])) ++i;
            if (i==s.size() || s[i++]!='>') throw Invalid{};
            return root;
        }
        if (s[i]=='%') {
            size_t next=name_end(s,i+1);
            if (next==i+1 || next==s.size() || s[next]!=';') throw Invalid{};
            i=next+1;
            continue;
        }
        auto rest=s.substr(i);
        if (rest.starts_with("<!--") || rest.starts_with("<?")) {
            i=markup(s,i);
            continue;
        }
        if (!rest.starts_with("<!")) throw Invalid{};
        i+=2;
        end=name_end(s,i);
        auto kind=s.substr(i,end-i);
        if (kind!="ENTITY" && kind!="ELEMENT" && kind!="ATTLIST" && kind!="NOTATION") throw Invalid{};
        if (end==s.size() || !space(s[end])) throw Invalid{};
        i=end;
        // A quoted value can contain apparent tags, comments and even ]>.
        while (i<s.size() && s[i]!='>') {
            if (s[i]=='<' || s[i]==']' || s[i]=='[') throw Invalid{};
            if (s[i]=='"' || s[i]==39) {
                i=s.find(s[i],i+1);
                if (i==View::npos) throw Invalid{};
            }
            ++i;
        }
        if (i==s.size()) throw Invalid{};
        ++i;
    }
    throw Invalid{};
}

// An inferred XML document supplies no program declarations. Check element
// boundaries instead of feeding apostrophes in comments to a code lexer.
// With no root, leave the original source to the ordinary inference rules.
inline bool document(View s) {
    std::vector<View> stack;
    View expected;
    bool seen=false;
    size_t i=0;
    while ((i=s.find('<',i))!=View::npos) {
        if (!seen && expected.empty() && s.substr(i).starts_with("<!DOCTYPE")) {
            expected=doctype(s,i);
            continue;
        }
        size_t end=markup(s,i);
        if (end!=i) { i=end; continue; }
        Tag tag(s,i);
        if (tag.close) {
            if (stack.empty() || stack.back()!=tag.name) throw Invalid{};
            stack.pop_back();
        } else {
            if (stack.size()>=256 || (seen && stack.empty())) throw Invalid{};
            if (!seen && !expected.empty() && expected!=tag.name) throw Invalid{};
            seen=true;
            if (!tag.empty) stack.push_back(tag.name);
        }
    }
    if (!stack.empty() || (!seen && !expected.empty())) throw Invalid{};
    return seen;
}
}
