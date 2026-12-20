#pragma once
#include "infer_lex.hpp"

namespace ct::profile::detail {
using namespace ct::symbols;

// References here point to tokens in one live lexer pass. No scopes or text
// are persisted. Every entry is popped once, including captured parameters.
class Scopes {
    struct Frame {
        Id end,caller;
        View owner;
        size_t mark;
    };
    std::vector<Frame> frames;
    std::vector<View> names;
    std::unordered_map<View,std::vector<View>> types;
public:
    explicit Scopes(Id size):frames{{size,missing,{},0}} {}
    View owner() const { return frames.back().owner; }
    Id caller() const { return frames.back().caller; }
    Id end() const { return frames.back().end; }

    // A nested scope cannot claim a suffix outside its enclosing body.
    void enter(Id past,Id function,View type) {
        if (past>end()) throw Invalid{};
        frames.push_back({past,function,type,names.size()});
    }

    // Expire declarations in reverse order before inspecting the next site.
    void advance(Id position) {
        while (position>=end() && frames.size()>1) {
            while (names.size()>frames.back().mark) {
                auto it=types.find(names.back());
                it->second.pop_back();
                if (it->second.empty()) types.erase(it);
                names.pop_back();
            }
            frames.pop_back();
        }
    }

    // A binding with no known type still hides an outer value or class.
    void bind(View name,View type) {
        names.push_back(name);
        types[name].push_back(type);
    }

    // Assignment is not a declaration. Discard an earlier type if an
    // assignment in a branch could change it, even after leaving that branch.
    void assign(View name,View type) {
        auto it=types.find(name);
        if (it==types.end()) bind(name,type);
        else if (it->second.back()!=type) it->second.back()={};
    }

    // Null means no binding. An empty view means a known but untyped value.
    const View* find(View name) const {
        auto it=types.find(name);
        return it==types.end() ? nullptr : &it->second.back();
    }
};
}
