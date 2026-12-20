#include "grammar_lexer.hpp"
#include "document_scope.hpp"

namespace ct::documents {
namespace {
using production::Token;
using production::Lexer;

class Grammar {
    const File& file;
    Output& out;
    Scope names;
    std::vector<Token> tokens;
    Id root=missing;
    Id mode=missing;

    // Return an empty sentinel for bounded lookahead at the end of input.
    View at(size_t i) const { return i<tokens.size()?tokens[i].text:View{}; }

    // Repeated productions and precedence declarations share a symbol.
    std::unordered_map<View,Id> definitions;
    Id define(Token token,View kind) {
        auto [it,inserted]=definitions.emplace(token.text,missing);
        if (!inserted) return it->second;
        auto id=out.node(token.pos,token.text,kind);
        it->second=id;
        names.define(id,"production",token.text);
        out.child(mode==missing?root:mode,id,token.pos,token.text);
        return id;
    }

    // Limit imported grammars to the current source directory.
    void import_file(Token token) {
        if (!token.identifier()) return;
        auto target=relative_file(file.path,token.text,".g4");
        if (target.empty()) return;
        out.use(root,token.pos,token.text,"includes:doc:"+target);
        names.add(target);
    }

    // Parse grammar-level declarations, leaving the cursor on the first rule.
    void options(size_t& i) {
        auto kind=at(i);
        i+=2;
        while (i<tokens.size() && at(i)!="}") {
            if (kind=="options" && at(i)=="tokenVocab" && at(i+1)=="=" && i+2<tokens.size())
                import_file(tokens[i+2]);
            if (kind=="tokens" && tokens[i].identifier()) define(tokens[i],"grammar-token");
            ++i;
        }
        if (i==tokens.size()) throw Invalid{};
        ++i;
    }

    // Ignore assignment labels, alternative names and lexer commands.
    void antlr_body(size_t& i,Id id) {
        bool command=false;
        for (;i<tokens.size() && at(i)!=";";++i) {
            auto t=tokens[i];
            if (t.text=="->") command=true;
            if (t.text=="|") command=false;
            if (command && i>=2 && at(i-1)=="(" && t.identifier()) {
                if (at(i-2)=="pushMode" || at(i-2)=="mode") names.use(id,t.pos,t.text,"antlr-mode");
                if (at(i-2)=="type") names.use(id,t.pos,t.text,"production");
            }
            if (command || !t.identifier() || t.text=="EOF" || t.text=="returns" ||
                at(i+1)=="=" || at(i+1)=="+=" || at(i-1)=="#" || at(i-1)=="<") continue;
            if (t.text=="options" && at(i+1)=="{") { options(i); --i; continue; }
            names.use(id,t.pos,t.text,"production",t.upper()?"uses":"calls");
        }
        if (i==tokens.size()) throw Invalid{};
        ++i;
    }

    // Rule arguments and action blocks were consumed by the lexer.
    void antlr_rules() {
        size_t i=0;
        if (at(i)=="lexer" || at(i)=="parser") ++i;
        if (at(i)!="grammar" || at(i+2)!=";" || !tokens[i+1].identifier()) throw Invalid{};
        auto name=tokens[i+1];
        root=out.node(name.pos,name.text,"antlr-grammar");
        out.define(root,"includes:doc:"+file.path);
        i+=3;
        while (i<tokens.size()) {
            auto key=at(i);
            if ((key=="options" || key=="tokens" || key=="channels") && at(i+1)=="{") {
                options(i);
            } else if (key=="import") {
                for (++i;i<tokens.size() && at(i)!=";";++i)
                    if (tokens[i].identifier() && at(i+1)!="=") import_file(tokens[i]);
                ++i;
            } else if (key=="mode" && at(i+2)==";") {
                auto t=tokens[i+1];
                mode=out.node(t.pos,t.text,"antlr-mode");
                names.define(mode,"antlr-mode",t.text);
                out.child(root,mode,t.pos,t.text);
                i+=3;
            } else if (key=="@") {
                i+=at(i+2)=="::"?4:2;
            } else if (key=="fragment" || key=="public" || key=="private" || key=="protected" ||
                       key=="catch" || key=="finally" || key==";") ++i;
            else {
                auto rule=tokens[i++];
                if (!rule.identifier()) throw Invalid{};
                while (i<tokens.size() && at(i)!=":" && at(i)!=";") ++i;
                if (at(i)!=":") throw Invalid{};
                auto id=define(rule,rule.upper()?"antlr-lexer-rule":"antlr-parser-rule");
                ++i;
                antlr_body(i,id);
            }
        }
    }

    // A double-quoted alias in a token declaration names the same terminal.
    // Skip the translation marker in _("text") without losing the alias.
    size_t terminals(size_t i) {
        Id last=missing;
        for (;i<tokens.size() && at(i)!=";" && !at(i).starts_with('%');++i) {
            auto t=tokens[i];
            if (t.text=="<") {
                while (i<tokens.size() && at(i)!=">") ++i;
                if (i==tokens.size()) throw Invalid{};
            } else if (t.text=="_" && at(i+1)=="(") continue;
            else if (t.identifier()) last=define(t,"grammar-token");
            else if (t.text.starts_with('"') && last!=missing) {
                names.define(last,"production",t.text);
                last=missing;
            }
        }
        return i;
    }

    // Bison permits terminal declarations in both the prologue and rule
    // section. Enter all symbols before resolving forward references.
    void bison_rules() {
        root=out.node({1,1},file.path,"bison-grammar");
        size_t first=0;
        for (size_t i=0;i<tokens.size();++i) {
            auto t=tokens[i];
            if (t.text=="%%") first=i+1;
            else if (t.text=="%token" || t.text=="%left" || t.text=="%right" ||
                     t.text=="%nonassoc" || t.text=="%precedence") i=terminals(i+1)-1;
            else if (t.identifier()) {
                if (i && at(i-1)=="%start") names.use(root,t.pos,t.text,"production","links");
                if (first && at(i+1)==":") define(t,"bison-rule");
            }
        }
        if (!first) throw Invalid{};
        Id owner=missing;
        for (size_t i=first;i<tokens.size();++i) {
            auto t=tokens[i];
            if (t.text==";") owner=missing;
            else if (t.identifier() && at(i+1)==":") {
                auto rule=definitions.find(t.text);
                if (rule==definitions.end()) throw Invalid{};
                owner=rule->second;
            }
            else if (owner!=missing && (t.identifier() || t.text.starts_with('"')))
                names.use(owner,t.pos,t.text,"production","uses?");
        }
    }
public:
    Grammar(const File& f,Output& o,bool antlr):file(f),out(o),names(o,f.path),
        tokens(Lexer(f.text,antlr).scan()) {}

    void run(bool antlr) {
        if (antlr) antlr_rules();
        else bison_rules();
        names.finish();
    }
};
}
void grammar(const File& file,Output& out,bool antlr) { Grammar(file,out,antlr).run(antlr); }
}
