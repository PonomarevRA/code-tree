#include "extra_lexer.hpp"
#include "symbols.hpp"
#include "preprocess.hpp"
#include "stream.hpp"
#include <algorithm>
#include <filesystem>
#include <tuple>

namespace ct {
namespace {
using symbols::View;

// .m also names MATLAB files. Count standalone MATLAB block markers only
// while choosing a provider. Within C-family code skip comments even when
// they start after a declaration. Preserve the original bytes for positions.
class DirectiveLines {
    View rest;
    bool matlab,block=false,continued=false;
    std::string rawEnd;
    size_t matlabDepth=0;

    char literal=0;

    // An escaped physical newline keeps an ordinary literal open. Resume
    // scanning before interpreting any comment or directive on the next line.
    size_t literal_end(View text,size_t start) {
        for (size_t i=start;i<text.size();++i) {
            if (text[i]==literal) {
                literal=0;
                return i+1;
            }
            if (text[i]=='\\' && i+1<text.size()) ++i;
        }
        if (!raw.ends_with('\\')) literal=0;
        return text.size();
    }

    // A raw string can span several physical lines in a C++ header.
    // Only copy its short closing delimiter, never the literal body.
    size_t quote_end(View line,size_t i) {
        if (line[i]=='"' && extra::cpp_raw_prefix(line.substr(0,i))) {
            auto open=line.substr(i+1,17).find('(');
            if (open!=View::npos) {
                rawEnd=")"+std::string(line.substr(i+1,open))+'"';
                return i+open+2;
            }
        }
        literal=line[i];
        return literal_end(line,i+1);
    }

    // Continue scanning after a declaration to catch trailing block comments.
    void scan() {
        auto line=symbols::trim(raw);
        if (continued) {
            continued=raw.ends_with('\\');
            return;
        }
        if (matlab && !block && rawEnd.empty() && !literal) {
            if (line=="%{") { ++matlabDepth; return; }
            if (matlabDepth) {
                if (line=="%}") --matlabDepth;
                return;
            }
            if (line.starts_with('%')) return;
        }
        size_t i=literal?literal_end(line,0):0;
        while (i<line.size()) {
            if (!rawEnd.empty()) {
                auto end=line.find(rawEnd,i);
                if (end==View::npos) return;
                i=end+rawEnd.size();
                rawEnd.clear();
                continue;
            }
            if (block) {
                auto end=line.find("*/",i);
                if (end==View::npos) return;
                block=false;
                i=end+2;
                continue;
            }
            if (symbols::space(line[i])) { ++i; continue; }
            auto tail=line.substr(i);
            if (tail.starts_with("//")) {
                continued=raw.ends_with('\\');
                return;
            }
            if (tail.starts_with("/*")) { block=true; i+=2; continue; }
            if (first.empty()) first=tail;
            // A C++ digit separator does not start a character literal.
            if (extra::digit(line[i])) {
                do ++i; while (i<line.size() && (extra::digit(line[i]) ||
                              extra::initial(line[i]) || line[i]==39));
            }
            else if (line[i]=='"' || line[i]=='\'') i=quote_end(line,i);
            else ++i;
        }
    }
public:
    View raw,first;
    explicit DirectiveLines(View text,bool detectMatlab=false):rest(text),matlab(detectMatlab) {}

    // Read one physical line, treating CRLF as a single newline.
    bool next() {
        if (rest.empty()) return false;
        raw=rest.substr(0,rest.find_first_of("\r\n"));
        rest.remove_prefix(raw.size());
        if (!rest.empty()) rest.remove_prefix(rest.starts_with("\r\n")?2:1);
        first={};
        scan();
        return true;
    }
};
}

// Only a visible directive at the start of a source line selects Objective-C.
bool objective_c(const File& file) {
    if (file.path.ends_with(".mm")) return true;
    bool matlab=file.path.ends_with(".m");
    if (!matlab && !file.path.ends_with(".h")) return false;
    std::string_view text=file.text;
    if (text.find('@')==text.npos && text.find("#import")==text.npos) return false;
    DirectiveLines lines(text,matlab);
    while (lines.next()) {
        auto line=lines.first;
        for (View marker:{"@interface","@implementation","@protocol","@class","@import","#import","@autoreleasepool"}) {
            if (!line.starts_with(marker)) continue;
            auto following=line.substr(marker.size());
            if (!following.empty() && (symbols::space(following.front()) || following.starts_with("/*")))
                return true;
        }
    }
    return false;
}
}

namespace ct::apple {
using namespace symbols;
using Tokens=std::vector<extra::Token>;

class Scanner {
    const File& file;
    const AppleDirectives& directives;
    bool metal;
    Output out;
    bool partial=false;
    Tokens t;

    // Only delimiter failures permit recovery. Never retry an unterminated
    // literal, an invalid comment or a limit violation as a source fragment.
    Tokens tokenize(View source) {
        try { return extra::Lexer(source,extra::Language::cpp).run(); }
        catch (const extra::Unbalanced&) {
            partial=true;
            return extra::Lexer(source,extra::Language::cpp).recover_cpp_declarations();
        }
    }

    View at(size_t i) const { return i<t.size()?t[i].text:View{}; }
    bool word(size_t i) const { return !at(i).empty() && extra::initial(at(i).front()); }
    Pos pos(size_t i) const { return {t[i].line,t[i].column}; }
    size_t next(size_t i) const {
        if (at(i)=="[" || at(i)=="(" || at(i)=="{") return t[i].mate+1;
        return i+1;
    }

    // A missing branch can change arity or selector spelling, even if the
    // tokens on either side form a valid shorter expression. Test just this
    // span so that neighboring statements in the same body remain usable.
    bool uncertain(size_t first,size_t last) const {
        const auto& gaps=directives.gaps;
        if (gaps.empty() || first>=t.size()) return false;
        auto begin=std::pair{t[first].line,t[first].column};
        auto gap=std::lower_bound(gaps.begin(),gaps.end(),begin);
        if (gap==gaps.end()) return false;
        return last>=t.size() || *gap<=std::pair{t[last].line,t[last].column};
    }

    // Keep full selector spelling, ignoring colons in nested message arguments.
    String selector(size_t first,size_t end) const {
        String name(at(first));
        if (at(first+1)!=":") return name;
        name+=':';
        for (size_t i=first+2;i<end;i=next(i)) {
            if (at(i)=="?") break;
            if (word(i) && i+1<end && at(i+1)==":") {
                name+=at(i);
                name+=':';
                if (name.size()>4096) throw Invalid{};
            }
        }
        return name;
    }

    // Bind self and explicit class receivers. A literal Metal function name
    // can be linked across languages without retaining other string arguments.
    void messages(Id caller,View owner,View sign,size_t begin,size_t end) {
        for (size_t i=begin;i<end;++i) {
            if (at(i)!="[" || !word(i+1) || !word(i+2) || i+2>=t[i].mate) continue;
            if (uncertain(i,t[i].mate)) continue;
            auto receiver=at(i+1);
            auto name=selector(i+2,t[i].mate);
            if (name=="newFunctionWithName:" && at(i+4)=="@" && at(i+5).starts_with('"')) {
                auto literal=at(i+5);
                auto shader=literal.substr(1,literal.size()-2);
                if (!shader.empty() && shader.size()<=256 &&
                    std::all_of(shader.begin(),shader.end(),[](char c){return extra::initial(c)||extra::digit(c);}))
                    out.use(caller,pos(i+2),shader,"uses:metal:"+String(shader));
            } else if (receiver=="self" || (receiver.front()>='A' && receiver.front()<='Z')) {
                auto target=receiver=="self"?owner:receiver;
                auto dispatch=receiver=="self"?sign:View("+");
                out.use(caller,pos(i+2),name,"objc:method:"+String(dispatch)+String(target)+":"+name);
            }
        }
    }

    // Method prototypes belong to the type but only bodies are callable.
    size_t method(size_t i,Id type,View owner) {
        auto start=next(i+1);
        if (!word(start)) return i+1;
        auto end=start;
        while (end<t.size() && at(end)!=";" && at(end)!="{" && at(end)!="@") end=next(end);
        if (uncertain(i,end)) return at(end)=="{" ? next(end) : end;
        auto name=selector(start,end);
        bool body=at(end)=="{";
        auto signature=String(at(i))+"["+String(owner)+" "+name+"]";
        auto id=out.node(pos(start),name,body?"objc-method":"objc-prototype",signature);
        out.child(type,id,pos(start),name);
        if (!body) return end;
        out.define(id,"objc:method:"+String(at(i))+String(owner)+":"+name);
        messages(id,owner,at(i),end+1,t[end].mate);
        return next(end);
    }

    // Record class/protocol relationships and named properties without
    // guessing runtime receiver types or manufacturing getter/setter calls.
    void objc(const std::vector<Include>& imports) {
        View owner;
        Id type=missing;
        for (size_t i=0;i<t.size();) {
            if (at(i)=="@" && at(i+1)=="end") { owner={}; type=missing; i+=2; continue; }
            auto kind=at(i+1);
            if (at(i)=="@" && word(i+2) && (kind=="interface" || kind=="implementation" || kind=="protocol")) {
                if (uncertain(i,i+2)) {
                    type=missing;
                    owner={};
                    i+=3;
                    continue;
                }
                owner=at(i+2);
                type=out.node(pos(i+2),owner,"objc-"+String(kind),String(kind)+" "+String(owner));
                bool category=at(i+3)=="(";
                if (kind=="protocol") out.define(type,"implements:objc:"+String(owner));
                else if (kind=="interface" && !category) {
                    out.define(type,"inherits:objc:"+String(owner));
                    out.define(type,"uses:objc:"+String(owner));
                } else out.use(type,pos(i+2),owner,"uses:objc:"+String(owner));
                i+=3;
                if (category) i=next(i);
                if (at(i)==":" && word(i+1) && !uncertain(i,i+1)) {
                    out.use(type,pos(i+1),at(i+1),"inherits:objc:"+String(at(i+1)));
                    i+=2;
                }
                if (at(i)=="<") {
                    for (++i;i<t.size() && at(i)!=">" && at(i)!="@";++i)
                        if (word(i)) out.use(type,pos(i),at(i),"implements:objc:"+String(at(i)));
                }
                continue;
            }
            if (type!=missing && at(i)=="@" && kind=="property") {
                auto property=i;
                i+=2;
                while (i<t.size() && at(i)!=";" && at(i)!="@") ++i;
                if (at(i)==";" && word(i-1) && !uncertain(property,i)) {
                    auto name=at(i-1);
                    auto id=out.node(pos(i-1),name,"objc-property",String(owner)+"."+String(name));
                    out.child(type,id,pos(i-1),name);
                }
                continue;
            }
            if (type!=missing && (at(i)=="-" || at(i)=="+") && at(i+1)=="(") i=method(i,type,owner);
            else i=next(i);
        }
        auto anchor=out.anchor("objc-file");
        out.define(anchor,"objc:unit:"+file.path);
        out.define(anchor,"includes:objc:"+file.path);
        // A quoted local import is a dependency only when it resolves inside the supplied root.
        for (const auto& item:imports) {
            if (item.path.size()>1023) continue;
            auto target=(std::filesystem::path(file.path).parent_path()/item.path).lexically_normal().generic_string();
            if (target.starts_with("../") || target.starts_with('/')) continue;
            out.use(anchor,{item.line,item.column},item.path,"includes:objc:"+target);
        }
    }

    Id arity(size_t open) const {
        if (t[open].mate==open+1 || (at(open+1)=="void" && t[open].mate==open+2)) return 0;
        Id count=1;
        for (size_t i=open+1;i<t[open].mate;i=next(i)) if (at(i)==",") ++count;
        return count;
    }

    // Track shader entry stages separately from ordinary helper functions.
    void shaders() {
        View stage;
        for (size_t i=0;i<t.size();++i) {
            if (at(i)=="kernel" || at(i)=="fragment" || at(i)=="vertex") stage=at(i);
            if (at(i)==";") stage={};
            if (at(i)=="struct" && word(i+1) && at(i+2)=="{" && !uncertain(i,i+2))
                out.node(pos(i+1),at(i+1),"metal-struct");
            if (at(i)=="{") { i=t[i].mate; continue; }
            if (!word(i) || at(i+1)!="(") continue;
            auto body=next(i+1);
            while (at(body)=="[") body=next(body);
            if (at(body)!="{") continue;
            if (uncertain(i,body)) {
                stage={};
                i=t[body].mate;
                continue;
            }
            auto name=String(at(i));
            auto count=arity(i+1);
            auto id=out.node(pos(i),name,stage.empty()?"metal-function":"metal-"+String(stage),
                             name+"("+std::to_string(count)+")");
            out.define(id,"metal:fn:"+name,count);
            if (!stage.empty()) out.define(id,"uses:metal:"+name);
            stage={};
            for (size_t j=body+1;j<t[body].mate;++j) {
                if (!word(j) || at(j+1)!="(" || at(j-1)=="." || at(j-1)=="->") continue;
                if (at(j)=="if" || at(j)=="for" || at(j)=="while" || at(j)=="switch" || at(j)=="return") continue;
                if (uncertain(j,t[j+1].mate)) continue;
                out.use(id,pos(j),at(j),"metal:fn:"+String(at(j)),arity(j+1));
            }
            i=t[body].mate;
        }
    }
public:
    // Tokens borrow the filtered source and identifier aliases for this scan only.
    Scanner(const File& input,const AppleDirectives& active):file(input),directives(active),metal(file.path.ends_with(".metal")),
        out(input,metal?"native-metal":"native-objc"),t(tokenize(input.text)) {
        const auto& aliases=directives.aliases;
        auto alias=aliases.begin();
        for (auto& token:t) {
            while (alias!=aliases.end() && std::tie(alias->line,alias->column)<std::tie(token.line,token.column))
                ++alias;
            if (alias==aliases.end()) break;
            if (alias->line==token.line && alias->column==token.column && !alias->name.empty())
                token.text=alias->name;
        }
    }
    // Publish declarations and uses from the same active branches.
    Facts run() {
        if (metal) shaders();
        else objc(directives.imports);
        auto facts=out.finish();
        if (partial || !directives.gaps.empty()) facts.errors=1;
        return facts;
    }
};
}

namespace ct {
// Only the temporary copy loses directives and comments. Keep the original
// bytes for documentation, plugin augmentation and subsequent source checks.
Facts scan_apple(File active,const std::vector<std::string>& defines,Syntax* syntax) {
    try {
        auto directives=preprocess_apple(active,defines);
        auto facts=apple::Scanner(active,directives).run();
        // A syntax-only outline of the original buffer could reintroduce
        // declarations from inactive branches or rejected function bodies.
        if (syntax && !facts.errors) syntax->augment(active,facts.nodes);
        return facts;
    }
    catch (const std::invalid_argument&) {}
    catch (const extra::Invalid&) {}
    catch (const symbols::Invalid&) {}
    Facts failed;
    if (!active.path.ends_with(".metal")) {
        symbols::Output out(active,"native-objc");
        auto anchor=out.anchor("objc-file");
        out.define(anchor,"objc:unit:"+active.path);
        failed=out.finish();
    }
    failed.errors=1;
    return failed;
}
}
