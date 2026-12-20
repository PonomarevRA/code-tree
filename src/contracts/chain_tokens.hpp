#pragma once
#include "documents.hpp"
#include "extra_lexer.hpp"

namespace ct::documents::chains {

// Token spans borrow the input for a single scan. Literal payloads are
// unavailable to declaration and expression matching.
class Tokens {
    std::vector<extra::Token> data;
public:
    explicit Tokens(View source):data(extra::Lexer(source,extra::Language::java).run()) {}
    size_t size() const { return data.size(); }
    View at(size_t i) const { return i<size() && !data[i].literal?data[i].text:View{}; }
    bool word(size_t i) const { return !at(i).empty() && extra::initial(at(i).front()); }
    Pos pos(size_t i) const { return {data[i].line,data[i].column}; }
    size_t next(size_t i) const {
        if (i<size() && data[i].mate!=extra::none && data[i].mate>i) return data[i].mate+1;
        return i+1;
    }
    // Only a quoted path following an import directive is consumed.
    View path(size_t i) const {
        if (i>=size() || !data[i].literal) return {};
        auto text=data[i].text;
        if (text.size()<3 || text.front()!='"' || text.back()!='"') return {};
        return text.substr(1,text.size()-2);
    }
    // Stay within a single declaration when looking for its body.
    size_t boundary(size_t i,size_t end) const {
        for (;i<end;i=next(i))
            if (at(i)=="{" || at(i)==";") break;
        return i;
    }
};

// Ambiguous local declarations cannot be selected by source order.
class Names {
    std::unordered_map<View,Id> ids;
public:
    void add(View name,Id id) {
        auto [it,unique]=ids.emplace(name,id);
        if (!unique) it->second=missing;
    }
    Id find(View name) const {
        auto it=ids.find(name);
        return it==ids.end()?missing:it->second;
    }
};

struct Body { Id id; size_t start,end; };
}
