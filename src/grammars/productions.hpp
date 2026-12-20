#pragma once
#include "grammars/common.hpp"

namespace ct::documents::formats {
enum class Dialect { peg, lark, ebnf };

// Keep the spelling as a borrowed slice. Literals are placeholders, so
// a PEG display name may separate a rule name from the equals sign.
struct Token {
    View text;
    bool head=false;
    bool literal=false;
    bool name() const { return !literal && !text.empty() && initial(text.front()); }
};

class Productions {
    Rules rules;
    Dialect dialect;
    std::vector<Token> tokens;
    std::vector<View> parameters;
    Id owner=missing;

    Token at(size_t i) const { return i<tokens.size()?tokens[i]:Token{}; }

    // A single question mark after a term is a quantifier in some
    // dialects. Only consume ISO special sequences at expression starts.
    bool special() const {
        if (tokens.empty()) return false;
        auto last=tokens.back().text;
        return last=="=" || last=="::=" || last=="," || last=="|" ||
               last=="(" || last=="[" || last=="{";
    }

    // Consume nested ISO comments without interpreting their quoted text.
    static size_t comment(View text,size_t i) {
        size_t depth=1;
        while (i+1<text.size()) {
            auto pair=text.substr(i,2);
            if (pair=="(*") { ++depth; i+=2; }
            else if (pair=="*)") {
                i+=2;
                if (!--depth) return i;
            } else ++i;
        }
        throw Invalid{};
    }

    // Skip comments and opaque embedded languages before recording tokens.
    // Square brackets denote character classes in PEG and options in EBNF.
    void scan(View text) {
        bool head=true;
        for (size_t i=0;i<text.size();) {
            size_t start=i;
            char c=text[i++];
            auto pair=text.substr(start,2);
            bool literal=false;
            if (space(c)) { if (c=='\n') head=true; continue; }
            if (pair=="//" || (c=='#' && dialect!=Dialect::ebnf)) {
                i=std::min(text.find('\n',i),text.size());
                continue;
            }
            if (pair=="/*" || (pair=="(*" && dialect==Dialect::ebnf)) {
                i=pair=="/*"?through(text,i+1,"*/"):comment(text,i+1);
                continue;
            }
            if (dialect==Dialect::peg && c=='{') {
                i=action(text,i);
                continue;
            }
            if (dialect==Dialect::ebnf && text.substr(start,3)=="…") { i+=2; continue; }
            if (initial(c)) i=identifier(text,start,dialect==Dialect::ebnf);
            else if (c=='\'' || c=='"' || c=='`' || (c=='?' && dialect==Dialect::ebnf && special()) ||
                     (c=='[' && dialect==Dialect::peg) || (c=='/' && dialect==Dialect::lark)) {
                literal=true;
                if (dialect==Dialect::ebnf && c=='`') i=through(text,i,"`");
                else i=quoted(text,i,c=='['?']':c);
                if (dialect==Dialect::peg && text.substr(i,1)=="i" &&
                    (i+1==text.size() || !word(text[i+1]))) ++i;
                if (dialect==Dialect::lark)
                    while (i<text.size() && View("imsux").find(text[i])!=View::npos) ++i;
            } else if (pair=="<-" || pair=="->") ++i;
            else if (text.substr(start,3)=="::=") i+=2;
            if (tokens.size()>=524288 || (!literal && i-start>1024)) throw Invalid{};
            tokens.push_back({text.substr(start,i-start),head,literal});
            head=false;
        }
    }

    // Only relative imports point to files in the submitted namespace.
    // Each imported symbol has its own alias to avoid leaking other rules.
    void imported(size_t i,size_t end) {
        bool relative=at(i).text==".";
        if (relative) ++i;
        String path;
        while (i<end && at(i).name() && at(i+1).text==".") {
            if (path.size()>2048) throw Invalid{};
            if (!path.empty()) path+='/';
            path+=at(i).text;
            i+=2;
        }
        auto file=relative && !path.empty()?relative_file(rules.file.path,path,".lark"):String{};
        for (;i<end;++i) {
            if (!at(i).name()) continue;
            auto source=at(i).text;
            if (at(i+1).text=="->" && i+2<end && at(i+2).name()) i+=2;
            auto name=at(i).text;
            auto id=rules.declare(name,"lark-import");
            if (file.empty()) continue;
            auto pos=rules.lines.location(name);
            rules.out.use(id,pos,name,"includes:doc:"+file);
            auto key=document_key("production",file,source);
            Writer target;
            target.data="doc:";
            target.text("links");
            target.text(key);
            rules.out.dependency(key);
            rules.out.reference(id,pos,source,target.data);
        }
    }

    // Lark declarations and imports introduce local symbols, while
    // directives such as %ignore must not be read as part of the last rule.
    size_t directive(size_t i) {
        auto keyword=at(i+1).text;
        if (keyword=="override" || keyword=="extend") return i+2;
        owner=missing;
        size_t end=i+1;
        while (end<tokens.size() && !at(end).head) ++end;
        if (keyword=="declare") {
            for (size_t j=i+2;j<end;++j)
                if (at(j).name()) rules.declare(at(j).text,"lark-terminal");
        } else if (keyword=="import") imported(i+2,end);
        return end;
    }

    // A Lark template's parameters bind only inside that production. A
    // priority follows the name or parameter list and precedes the colon.
    size_t lark_head(size_t i) {
        size_t j=i+1;
        if (at(j).text=="{") {
            ++j;
            while (j<tokens.size() && !at(j).head && (at(j).name() || at(j).text==",")) ++j;
            if (at(j).text!="}") return 0;
            ++j;
        }
        if (at(j).text==".") {
            ++j;
            if (at(j).text=="-") ++j;
            while (at(j).text.size()==1 && at(j).text.front()>='0' && at(j).text.front()<='9') ++j;
        }
        if (at(j).text!=":") return 0;
        parameters.clear();
        for (size_t k=i+1;k<j;++k) if (at(k).name()) {
            if (parameters.size()>=128) throw Invalid{};
            parameters.push_back(at(k).text);
        }
        return j+1;
    }

    // Leading underscores hide Lark tree nodes without changing terminal case.
    static bool terminal(View name) {
        while (name.starts_with('_')) name.remove_prefix(1);
        return !name.empty() && name.front()>='A' && name.front()<='Z';
    }

    // Recognize declaration boundaries independently of semicolon style.
    size_t definition(size_t i) {
        auto name=at(i).text;
        auto j=i+1;
        View kind;
        if (dialect==Dialect::lark) {
            j=lark_head(i);
            if (!j) return 0;
            kind=terminal(name)?"lark-terminal":"lark-rule";
        } else if (dialect==Dialect::peg) {
            if (at(j).literal) ++j;
            if (at(j).text!="=" && at(j).text!="<-") return 0;
            kind="peg-rule";
            ++j;
        } else {
            if (at(j).text!="=" && at(j).text!="::=") return 0;
            kind="ebnf-rule";
            ++j;
        }
        owner=rules.declare(name,kind);
        return j;
    }

    // PEG captures and Lark aliases label a result. They are not calls.
    void reference(size_t i) {
        auto name=at(i).text;
        if (owner==missing) return;
        if (dialect==Dialect::peg && at(i+1).text==":") return;
        if (dialect==Dialect::lark && i && at(i-1).text=="->") return;
        if (std::find(parameters.begin(),parameters.end(),name)!=parameters.end()) return;
        auto relation=dialect==Dialect::lark && terminal(name)?"uses":"calls";
        rules.names.use(owner,rules.lines.location(name),name,"production",relation);
    }

public:
    Productions(const File& f,Output& o,Dialect d):rules(f,o),dialect(d) {}

    // Capture all local exports first, allowing recursive and forward calls.
    void run() {
        scan(rules.file.text);
        for (size_t i=0;i<tokens.size();) {
            auto token=at(i);
            if (dialect==Dialect::lark && token.text=="%") {
                i=directive(i);
                continue;
            }
            if (token.name()) {
                auto next=definition(i);
                if (next) { i=next; continue; }
                reference(i);
            } else if (token.text==";" || (dialect==Dialect::ebnf && token.text==".")) owner=missing;
            ++i;
        }
        if (dialect==Dialect::peg) rules.finish("peg-grammar");
        else if (dialect==Dialect::lark) rules.finish("lark-grammar");
        else rules.finish("ebnf-grammar");
    }
};
}
