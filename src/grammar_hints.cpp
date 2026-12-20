#include "grammar_hints.hpp"
#include "grammar_lexer.hpp"
#include "snapshot.hpp"
#include <sstream>

namespace ct {
namespace {
using documents::production::Token;
using documents::production::Lexer;
using Terms=std::vector<Text>;
using Dictionary=std::map<Text,Text>;
struct Alternative { Text name; Terms terms; };

// Accept only words understood by the universal lexer and literal paired
// delimiters. Escaped strings and regular expressions are not keywords.
Text literal(Text token) {
    if (token.size()<3 || token.size()>66 || (token.front()!='\'' && token.front()!='"') ||
        token.front()!=token.back()) return {};
    token.remove_prefix(1);
    token.remove_suffix(1);
    if (token.size()==1 && Text("(){}[];").find(token.front())!=Text::npos) return token;
    if (token.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_")!=Text::npos)
        return {};
    if (token.front()>='0' && token.front()<='9') return {};
    return token;
}

bool identifier(Text name) {
    return name=="ID" || name=="IDENT" || name=="NAME" || name=="Identifier" ||
           name=="IDENTIFIER" || name=="identifier" || name=="ident" || name=="name";
}

bool keyword(Text term) {
    return !term.empty() && Text("(){}[];").find(term.front())==Text::npos;
}

// Split top-level alternatives only. Preserve grammar grouping as opaque
// terms so a terminal inside an optional subexpression cannot start a rule.
class Extractor {
    std::vector<Token> tokens;
    Dictionary aliases;
    std::vector<Alternative> rules;
    std::map<Text,const Terms*> bodies;
    std::set<Text> conflicts;
    Text at(size_t i) const { return i<tokens.size()?tokens[i].text:Text{}; }
    Text value(Text t) const {
        auto found=aliases.find(t);
        return found==aliases.end()?literal(t):found->second;
    }
    void alias(Text key,Text text) {
        auto word=literal(text);
        if (word.empty()) return;
        auto [it,first]=aliases.emplace(key,word);
        if (!first && it->second!=word) it->second={};
    }

    // Resolve Bison %token NAME "alias" and ANTLR single-literal lexer rules.
    void collect(bool antlr) {
        size_t i=0;
        if (!antlr) {
            for (;i<tokens.size() && at(i)!="%%";++i) {
                if (at(i)!="%token") continue;
                while (i+1<tokens.size() && !at(i+1).starts_with('%') && at(i+1)!=";") {
                    ++i;
                    if (tokens[i].identifier()) alias(at(i),at(i+1));
                }
            }
            if (i==tokens.size()) throw symbols::Invalid{};
            ++i;
        }
        while (i<tokens.size()) {
            if (!tokens[i].identifier() || at(i+1)!=":") { ++i; continue; }
            auto name=at(i);
            bool lexer=antlr && tokens[i].upper();
            i+=2;
            if (lexer && at(i+1)==";") alias(name,at(i));
            Terms terms;
            unsigned depth=0;
            for (;i<tokens.size();++i) {
                auto term=at(i);
                if (term==";" || (!depth && term=="|")) {
                    if (!lexer && !terms.empty()) rules.push_back({name,std::move(terms)});
                    terms.clear();
                    if (term==";") break;
                    continue;
                }
                if (term=="(") ++depth;
                if (term==")" && depth) --depth;
                if (antlr && tokens[i].identifier() && (at(i+1)=="=" || at(i+1)=="+=")) { ++i; continue; }
                if (terms.size()<128) terms.push_back(term);
                else terms.back()={};
            }
            if (i==tokens.size() || depth) throw symbols::Invalid{};
            ++i;
        }
    }

    // Require evidence of an identifier slot and both block boundaries.
    // The parser does not need to know the language or its function keyword.
    void extract(const Alternative& rule,GrammarHints& out) {
        const auto& terms=rule.terms;
        if (terms.size()<2 || !identifier(terms[1])) return;
        auto prefix=value(terms[0]);
        if (!keyword(prefix) || prefix=="if" || prefix=="while" || prefix=="for" ||
            prefix=="switch" || prefix=="case") return;
        auto key=std::string(prefix);
        if (terms.size()==2 || (terms.size()==3 && value(terms[2])==";")) {
            if (rule.name.find("call")!=Text::npos || rule.name.find("Call")!=Text::npos ||
                rule.name.find("invoke")!=Text::npos) out.calls.insert(key);
            return;
        }
        size_t body=2;
        bool parameters=value(terms[2])=="(";
        if (parameters) {
            while (body<terms.size() && value(terms[body])!=")") ++body;
            ++body;
        }
        if (body>=terms.size()) return;
        auto open=value(terms[body]),close=value(terms.back());
        // Inline only one uniquely defined body. Never walk recursive rules
        // or merge competing alternatives with different delimiters.
        if (body+1==terms.size()) {
            auto found=bodies.find(terms[body]);
            if (found==bodies.end() || !found->second || found->second->size()<2) return;
            open=value(found->second->front());
            close=value(found->second->back());
        }
        bool braces=(open=="{" && close=="}") || (open=="[" && close=="]");
        if (!braces && !(keyword(open) && keyword(close) && open!=close && prefix!=close)) return;
        GrammarHints::Declaration shape{"grammar:"+std::string(rule.name),std::string(open),
                                       std::string(close),parameters};
        auto [it,first]=out.declarations.emplace(key,shape);
        if (!first && it->second!=shape) conflicts.insert(prefix);
    }
public:
    GrammarHints run(const File& file,bool antlr) {
        tokens=Lexer(file.text,antlr).scan(true);
        collect(antlr);
        GrammarHints result;
        for (const auto& rule:rules) {
            auto [it,first]=bodies.emplace(rule.name,&rule.terms);
            if (!first) it->second=nullptr;
        }
        for (auto& rule:rules) extract(rule,result);
        for (auto key:conflicts) result.declarations.erase(std::string(key));
        for (auto& [key,_]:result.declarations) result.calls.erase(key);
        if (result.declarations.empty() || result.declarations.size()+result.calls.size()>128)
            throw std::invalid_argument("no unambiguous bounded declaration profile");
        return result;
    }
};
}

// Use the regular grammar reader for syntax checks and the same lexer for
// learning. Ignore embedded target code even when it contains fake rules.
GrammarHints grammar_hints(const File& file) {
    auto provider=document_provider(file.path);
    if (provider!="native-antlr" && provider!="native-bison")
        throw std::invalid_argument("expected .g4, .y, .yy or .yacc grammar");
    if (scan_document(file).errors) throw std::invalid_argument("invalid grammar");
    try { return Extractor().run(file,provider=="native-antlr"); }
    catch (const symbols::Invalid&) { throw std::invalid_argument("invalid grammar profile"); }
}

// Canonical order also provides the update contract for a suffix.
std::string GrammarHints::json() const {
    std::ostringstream out;
    out<<"{\"declarations\":[";
    bool first=true;
    for (const auto& [name,shape]:declarations) {
        if (!first) out<<',';
        out<<"{\"keyword\":"<<quote(name)<<",\"rule\":"<<quote(shape.rule)
           <<",\"parameters\":"<<(shape.parameters?"true":"false")
           <<",\"open\":"<<quote(shape.open)<<",\"close\":"<<quote(shape.close)<<"}";
        first=false;
    }
    out<<"],\"calls\":[";
    first=true;
    for (const auto& word:calls) {
        if (!first) out<<',';
        out<<quote(word);
        first=false;
    }
    out<<"]}";
    return out.str();
}
}
