#pragma once
#include "projects_common.hpp"

namespace ct::projects {
// Restrict dependency collection to complete statements with literal operands.
// Keep punctuation distinct from strings so quoted calls cannot become syntax.
struct GradleToken {
    View text;
    bool quoted=false;
    bool is(View name) const { return !quoted && text==name; }
};

// Discard interpolation, escaped and multiline strings as a single opaque token.
inline GradleToken gradle_token(View& text) {
    if (text.starts_with('"') || text.starts_with('\'')) {
        auto quote=text.substr(0,1);
        text.remove_prefix(1);
        if (text.size()>=2 && text[0]==quote.front() && text[1]==quote.front()) {
            text.remove_prefix(2);
            through(text,std::string(3,quote.front()));
            return {{},true};
        }
        auto original=text;
        bool plain=true;
        while (!text.empty()) {
            char c=text.front();
            text.remove_prefix(1);
            if (c==quote.front()) {
                auto size=original.size()-text.size()-1;
                return {plain ? original.substr(0,size) : View{},true};
            }
            if (c=='\\' && !text.empty()) { text.remove_prefix(1); plain=false; }
            else if (c=='$') plain=false;
            else if (c=='\n' || c=='\r') throw Invalid{};
        }
        throw Invalid{};
    }
    size_t n=1;
    if (word(text.front())) while (n<text.size() && word(text[n])) ++n;
    auto token=text.substr(0,n);
    text.remove_prefix(n);
    return {token,false};
}

// Resolve logical Gradle paths using the conventional directory layout only.
// The graph resolver filters candidates by the actual input file list.
inline void gradle_module(Output& out,View name,bool settings) {
    if (!settings && !name.starts_with(':')) return;
    if (name.starts_with(':')) name.remove_prefix(1);
    if (name.empty() || name.size()>max_path || name.starts_with(':') || name.ends_with(':')) return;
    std::string value;
    for (char c:name) {
        if (c==':') {
            if (value.ends_with('/')) return;
            value+='/';
        } else if (word(c) || c=='-') value+=c;
        else return;
    }
    auto base=settings ? View(out.dir) : View(".");
    for (auto file:{"/build.gradle","/build.gradle.kts"})
        out.add(out.result.references,path(base,value+file));
}

struct GradleStatement {
    std::vector<GradleToken> token;
    size_t pos=0;
    bool skip=false;

    bool take(View value) {
        if (pos==token.size() || !token[pos].is(value)) return false;
        ++pos;
        return true;
    }
    View string() {
        if (pos==token.size() || !token[pos].quoted) return {};
        return token[pos++].text;
    }

    // Match settings includes, apply-from scripts and explicit dependency calls.
    // Reject compound expressions rather than extracting strings from them.
    void emit(Output& out,bool deps,bool settings) {
        if (skip || token.empty()) return;
        if (!deps && settings && take("include")) {
            bool paren=take("(");
            std::vector<View> names;
            while (pos<token.size() && token[pos].quoted) {
                names.push_back(string());
                if (!take(",")) break;
            }
            if ((paren && !take(")")) || pos!=token.size()) return;
            for (auto name:names) gradle_module(out,name,true);
        } else if (!deps && take("apply")) {
            bool paren=take("(");
            if (!take("from") || (!take(":") && !take("="))) return;
            auto file=string();
            if ((paren && !take(")")) || pos!=token.size()) return;
            if (file.ends_with(".gradle") || file.ends_with(".gradle.kts")) out.reference(file);
        } else if (deps && (take("implementation") || take("api") || take("compileOnly") ||
                   take("runtimeOnly") || take("testImplementation") || take("testRuntimeOnly") ||
                   take("annotationProcessor") || take("compile") || take("testCompile"))) {
            bool paren=take("(");
            if (!take("project") || !take("(")) return;
            if (take("path") && !take(":") && !take("=")) return;
            auto module=string();
            if (!take(")") || (paren && !take(")")) || pos!=token.size()) return;
            gradle_module(out,module,false);
        }
    }
};

// Braces must be at the top level to open a dependencies block. Neither
// conditionals nor task closures are traversed for project configuration.
inline void gradle(Output& out,View text,bool settings) {
    GradleStatement stmt;
    bool deps=false;
    size_t depth=0,paren=0;
    auto finish=[&] {
        if (stmt.token.empty()) return;
        if (!depth || (depth==1 && deps)) stmt.emit(out,deps,settings);
        // Without braces a conditional may govern the next line. Do not
        // attribute that line to the surrounding unconditional block.
        auto head=stmt.token.front();
        stmt.skip=(head.is("if") || head.is("while") || head.is("for") || head.is("else")) &&
                  (stmt.token.back().is(")") || stmt.token.back().is("else"));
        stmt.token.clear();
        stmt.pos=0;
    };
    while (!text.empty()) {
        if (text.starts_with("//")) { text.remove_prefix(std::min(text.find_first_of("\r\n"),text.size())); continue; }
        if (text.starts_with("/*")) { text.remove_prefix(2); through(text,"*/"); continue; }
        if (text.starts_with('\n') || text.starts_with('\r') || text.starts_with(';')) {
            text.remove_prefix(1);
            if (!paren) finish();
            continue;
        }
        if (space(text.front())) { text.remove_prefix(1); continue; }
        auto t=gradle_token(text);
        if (t.is("{")) {
            if (!depth) deps=!paren && !stmt.skip && stmt.token.size()==1 && stmt.token[0].is("dependencies");
            if (++depth>max_depth) throw Invalid{};
            stmt.token.clear();
            stmt.skip=false;
        } else if (t.is("}")) {
            if (!depth) throw Invalid{};
            finish();
            if (!--depth) deps=false;
            stmt.skip=false;
        } else {
            if (t.is("(") && ++paren>max_depth) throw Invalid{};
            if (t.is(")")) {
                if (!paren) throw Invalid{};
                --paren;
            }
            if (stmt.token.size()>=65536) throw Invalid{};
            stmt.token.push_back(t);
        }
    }
    if (depth || paren) throw Invalid{};
    finish();
}
}
