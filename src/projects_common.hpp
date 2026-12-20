#pragma once
#include "projects.hpp"
#include <algorithm>
#include <cctype>
#include <set>
#include <string_view>

namespace ct::projects {
using View=std::string_view;
using Strings=std::vector<std::string>;
struct Invalid {};
constexpr size_t max_path=4096, max_depth=96;

inline bool space(char c) { return std::isspace(static_cast<unsigned char>(c)); }
inline bool letter(char c) { return (c>='A' && c<='Z') || (c>='a' && c<='z') || c=='_'; }
inline bool digit(char c) { return c>='0' && c<='9'; }
inline bool word(char c) { return letter(c) || digit(c); }

// Ignore outer whitespace in unquoted lists and XML text fields.
inline View trim(View value) {
    while (!value.empty() && space(value.front())) value.remove_prefix(1);
    while (!value.empty() && space(value.back())) value.remove_suffix(1);
    return value;
}

// Match build directives without changing the spelling of symbols or paths.
inline std::string lower(View value) {
    std::string result(value);
    for (auto& c:result)
        if (c>='A' && c<='Z') c+='a'-'A';
    return result;
}

// Iterate semicolon-separated values without making another copy of the list.
template<class Action> void parts(View value,View delimiters,Action action) {
    while (!value.empty()) {
        auto end=value.find_first_of(delimiters);
        auto item=trim(value.substr(0,end));
        if (!item.empty()) action(item);
        if (end==View::npos) break;
        value.remove_prefix(end+1);
    }
}

// Whitelist literal path components. Reject variables, schemes, control bytes,
// absolute paths and patterns other than the single star accepted by TS.
inline bool literal(View raw,bool pattern=false) {
    if (raw.empty() || raw.size()>max_path || raw.front()=='/' || raw.front()=='\\' || raw!=trim(raw))
        return false;
    for (unsigned char c:raw) {
        if (c=='*' && pattern) { pattern=false; continue; }
        if (c<128 && !word(c) && View("/\\.-+ @").find(c)==View::npos) return false;
    }
    return true;
}

// Lexical normalization only. No stat, filesystem canonicalization or reads.
// A dot denotes the input root. An empty result means unsafe or unknown.
inline std::string path(View base,View raw,bool pattern=false) {
    if (!literal(raw,pattern)) return {};
    std::string out(base=="." ? View{} : base);
    while (!raw.empty()) {
        auto end=raw.find_first_of("/\\");
        auto piece=raw.substr(0,end);
        if (piece=="..") {
            if (out.empty() || out.find('*')!=std::string::npos) return {};
            auto slash=out.rfind('/');
            out.resize(slash==std::string::npos ? 0 : slash);
        } else if (!piece.empty() && piece!=".") {
            if (piece!=trim(piece) || piece.back()=='.') return {};
            if (!out.empty()) out+='/';
            out+=piece;
        }
        if (end==View::npos) break;
        raw.remove_prefix(end+1);
    }
    if (out.size()>max_path) return {};
    return out.empty() ? "." : out;
}

// Only a bare symbol or a simple integer/boolean constant can affect defines.
inline bool constant(View def) {
    if (def.empty() || def.size()>256 || !letter(def.front())) return false;
    auto eq=def.find('=');
    auto name=def.substr(0,eq);
    if (!std::all_of(name.begin(),name.end(),word)) return false;
    if (eq==View::npos) return true;
    auto value=def.substr(eq+1);
    if (value=="true" || value=="false") return true;
    if (value.starts_with('-') || value.starts_with('+')) value.remove_prefix(1);
    if (value.starts_with("0x") || value.starts_with("0X")) {
        value.remove_prefix(2);
        return !value.empty() && std::all_of(value.begin(),value.end(),[](unsigned char c){return std::isxdigit(c);});
    }
    return !value.empty() && std::all_of(value.begin(),value.end(),digit);
}

// Limit amplification from repeated relative names in a deep input tree.
// Keep discovery order, including tsconfig path fallback order.
struct Output {
    Project& result;
    std::string dir;
    size_t budget=8*1024*1024;
    std::set<std::pair<const Strings*,std::string>> seen{};

    void charge(size_t n) {
        if (n>budget) throw Invalid{};
        budget-=n;
    }
    void add(Strings& list,std::string value) {
        if (value.empty()) return;
        charge(value.size()+64);
        if (seen.emplace(&list,value).second) list.push_back(std::move(value));
    }
    void define(View value) {
        if (constant(value)) add(result.defines,std::string(value));
    }
    void include(View value) { add(result.includes,path(dir,value)); }
    void source(View value) { add(result.sources,path(dir,value)); }
    void reference(View value) { add(result.references,path(dir,value)); }
};

// Consume a complete delimiter or fail without interpreting trailing fragments.
inline void through(View& input,View end) {
    auto pos=input.find(end);
    if (pos==View::npos) throw Invalid{};
    input.remove_prefix(pos+end.size());
}
}
