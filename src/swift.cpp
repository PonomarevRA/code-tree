#include "modern_grouped.hpp"
#include "modern_lexer.hpp"
#include "symbols.hpp"
#include <unordered_set>

namespace ct::swift {
using namespace symbols;
using modern::Token;
using Names=std::unordered_set<View>;

// SwiftPM targets normally occupy Sources/<target> or Tests/<target>.
// For a loose checkout, prefer the immediate directory over a global guess.
static String module(View path) {
    auto end=path.rfind('/')+1;
    for (View folder:{"Sources/","Tests/"}) {
        auto start=path.rfind(folder);
        if (start==View::npos || (start && path[start-1]!='/')) continue;
        auto slash=path.find('/',start+folder.size());
        if (slash!=View::npos) end=slash+1;
    }
    return "swift:module:"+String(path.substr(0,end))+":";
}

struct Function {
    size_t name,open,body;
    View owner;
    bool shared;
};

struct Arguments {
    String labels;
    std::vector<size_t> defaults;
    std::unordered_map<View,View> bindings;
    size_t callback=View::npos;
};

class Scanner {
    const File& file;
    const std::vector<Token> tokens;
    const String local,shared;
    Output out;
    std::vector<Function> functions;
    std::unordered_set<String> declared;
    Names types;
    size_t budget;

    View at(size_t i) const { return i<tokens.size()?tokens[i].text:View{}; }
    bool word(size_t i) const { return !at(i).empty() && modern::first(at(i).front()); }
    Pos pos(size_t i) const { return {tokens[i].line,tokens[i].column}; }
    size_t next(size_t i) const {
        if (i<tokens.size() && tokens[i].end!=modern::none) return tokens[i].end+1;
        return i+1;
    }

    // Limit lookahead into generic parameter lists and return types.
    size_t angles(size_t i) const {
        if (at(i)!="<") return i;
        int depth=1;
        for (size_t j=i+1;j<tokens.size() && j-i<128;j=next(j)) {
            if (at(j)=="<") ++depth;
            if (at(j)==">" && --depth==0) return j+1;
            if (at(j)=="{" || at(j)==";") break;
        }
        return i;
    }

    bool visible(size_t i) const {
        static const Names flags{"static","class","override","final","mutating","nonmutating","nonisolated",
                                 "required","convenience","distributed","indirect","prefix","postfix"};
        while (flags.contains(at(i-1))) --i;
        return at(i-1)!="private" && at(i-1)!="fileprivate";
    }

    static String member(View owner,View name) {
        return owner.empty()?String(name):String(owner)+"#"+String(name);
    }

    // A requirement without a body cannot own subsequent calls.
    size_t routine(size_t i,size_t end,View owner,bool exposed,bool nested) {
        bool init=at(i)=="init" && !owner.empty() && at(i-1)!=".";
        if (!init && at(i)!="func") return i;
        size_t name=init?i:i+1;
        if (!word(name)) return i;
        auto open=angles(name+1);
        if (init && (at(open)=="?" || at(open)=="!")) ++open;
        if (at(open)!="(") return i;
        for (size_t j=next(open);j<end && j-next(open)<128;j=next(j)) {
            if (at(j)=="func" || at(j)=="init" || at(j)=="var" || at(j)=="let" || at(j)==";") break;
            if (at(j)!="{") continue;
            if (!nested) {
                auto label=member(owner,at(name));
                if (label.size()+128>budget) throw Invalid{};
                budget-=label.size()+128;
                declared.insert(label);
                functions.push_back({name,open,j,owner,exposed && visible(i)});
            }
            return next(j);
        }
        return i;
    }

    // Record nominal types and extension targets. A protocol in an
    // inheritance list denotes conformance, a class denotes a base type.
    void nominal(size_t i,size_t body) {
        auto kind=at(i),name=at(i+1);
        auto id=out.node(pos(i+1),name,kind,String(kind)+" "+String(name));
        auto key=(types.contains(name)?local:shared)+String(name);
        if (kind=="extension") out.use(id,pos(i+1),name,"uses:"+key);
        else {
            out.define(id,"uses:"+key);
            out.define(id,"swift:base:"+key);
            if (kind=="protocol") out.define(id,"inherits:swift:"+key);
        }
        auto k=angles(i+2);
        if (at(k)!=":") return;
        while (++k<body && word(k)) {
            if (at(k+1)==".") break;
            out.use(id,pos(k),at(k),(kind=="protocol"?"inherits:swift:":"swift:base:")+(types.contains(at(k))?local:shared)+String(at(k)));
            k=angles(k+1);
            if (at(k)!=",") break;
        }
    }

    // Only descend into a nominal body. Nested local functions are masked
    // during call collection and do not leak to other implementation files.
    void scope(size_t start,size_t end,View owner,bool exposed) {
        static const Names kinds{"actor","class","struct","protocol","extension","enum"};
        for (size_t i=start;i<end;) {
            if (owner.empty() && kinds.contains(at(i)) && word(i+1) && at(i+1)!="func") {
                size_t j=i+2;
                while (j<end && j-i<128 && at(j)!="{" && at(j)!=";" && at(j)!="func") j=next(j);
                if (at(j)=="{") {
                    nominal(i,j);
                    scope(j+1,tokens[j].end,at(i+1),visible(i) && !types.contains(at(i+1)));
                    i=next(j);
                    continue;
                }
            }
            auto after=routine(i,end,owner,exposed,false);
            i=after>i?after:next(i);
        }
    }

    // Distinguish external argument labels from internal variable names.
    // Only trailing defaults may be omitted by the fast lookup.
    Arguments arguments(size_t open,bool declaration) {
        Arguments args;
        for (size_t i=open+1;i<tokens[open].end;) {
            size_t j=i;
            bool optional=false,closure=false;
            while (j<tokens[open].end && at(j)!=",") {
                if (at(j)=="=") optional=true;
                if (!optional && at(j)=="->") closure=true;
                j=declaration && at(j)=="<"?std::max(j+1,angles(j)):next(j);
            }
            if (j==i) { ++i; continue; }
            if (optional) args.defaults.push_back(args.labels.size());
            else args.defaults.clear();
            args.callback=closure?args.labels.size():View::npos;
            if (declaration && word(i)) {
                auto internal=word(i+1) && at(i+2)==":"?i+1:i;
                auto type=internal+2;
                args.bindings[at(internal)]=at(internal+1)==":" && word(type)?at(type):View{};
                args.labels+=at(i);
            } else args.labels+=word(i) && at(i+1)==":"?at(i):"_";
            args.labels+=':';
            if (args.labels.size()>8192 || args.defaults.size()>64) throw Invalid{};
            i=j+1;
        }
        return args;
    }

    // Use receiver type evidence from an annotation or direct constructor.
    // Unknown bindings still hide free functions of the same spelling.
    void bindings(const Function& fn,Arguments& args) {
        auto end=tokens[fn.body].end;
        for (size_t i=fn.body+1;i<end;++i) {
            auto after=routine(i,end,{},false,true);
            if (after>i) { args.bindings[at(i+1)]={}; i=after-1; continue; }
            if ((at(i)!="var" && at(i)!="let") || !word(i+1)) continue;
            auto type=at(i+3);
            bool typed=at(i+2)==":" || (at(i+2)=="=" && at(i+4)=="(" &&
                       !type.empty() && type.front()>='A' && type.front()<='Z');
            args.bindings[at(i+1)]=typed && word(i+3)?type:View{};
        }
    }

    String lookup(const Function& fn,const Arguments& args,size_t i) const {
        View name=at(i),owner;
        if (at(i-1)=="." || at(i-1)=="?.") {
            // Forced unwrapping preserves the receiver's nominal type.
            auto object=at(i-2)=="!" ? i-3 : i-2;
            auto receiver=at(object);
            if (!word(object) || at(object-1)=="." || at(object-1)=="?.") return {};
            auto item=args.bindings.find(receiver);
            if (receiver=="self" || receiver=="Self") owner=fn.owner;
            else if (item!=args.bindings.end()) owner=item->second;
            else if (receiver.front()>='A' && receiver.front()<='Z') owner=receiver;
            if (owner.empty()) return {};
        } else {
            if (args.bindings.contains(name)) return {};
            if (!fn.owner.empty() && declared.contains(member(fn.owner,name))) owner=fn.owner;
            else if (!declared.contains(String(name)) && name.front()>='A' && name.front()<='Z') {
                owner=name;
                name="init";
            }
        }
        auto label=member(owner,name);
        return (declared.contains(label)?local:shared)+label+"(";
    }

    void emit(const Function& fn) {
        auto args=arguments(fn.open,true);
        auto label=member(fn.owner,at(fn.name))+"(";
        auto id=out.node(pos(fn.name),at(fn.name),fn.owner.empty()?"function":"method",label+args.labels+")");
        auto publish=[&](const String& labels) {
            out.define(id,local+label+labels+")");
            if (fn.shared) out.define(id,shared+label+labels+")");
        };
        publish(args.labels);
        for (auto cut:args.defaults) publish(args.labels.substr(0,cut));
        if (args.callback!=View::npos) publish(args.labels.substr(0,args.callback)+"@");
        bindings(fn,args);
        calls(fn,id,args);
    }

    // Record each site independently, including calls inside closures.
    void calls(const Function& fn,Id id,const Arguments& args) {
        static const Names skip{"if","while","for","switch","catch","return","throw","func","try","else",
                                "defer","guard","do","in","await","repeat","where"};
        auto end=tokens[fn.body].end;
        for (size_t i=fn.body+1;i<end;++i) {
            auto after=routine(i,end,{},false,true);
            if (after>i) { i=after-1; continue; }
            if (!word(i) || skip.contains(at(i)) || at(i-1)=="@") continue;
            size_t open=angles(i+1);
            if (at(open)==")") {
                auto grouped=syntax::grouped_call(tokens,i,end);
                if (grouped!=i && !tokens[grouped].breakBefore) open=grouped;
            }
            bool parens=at(open)=="(";
            auto tail=parens?next(open):open;
            // Swift accepts trailing closures across line breaks, including
            // the physical lines consumed by a nested block comment.
            bool trailing=at(tail)=="{" &&
                          at(i-1)!="if" && at(i-1)!="while" && at(i-1)!="switch";
            if (!parens && !trailing) continue;
            auto key=lookup(fn,args,i);
            if (!key.empty()) {
                if (parens) key+=arguments(open,false).labels;
                if (trailing) key+='@';
                key+=')';
            }
            out.use(id,pos(i),at(i),key);
        }
    }

public:
    explicit Scanner(const File& input):file(input),tokens(modern::Lexer(file.text,modern::Lang::swift).run()),
        local("swift:file:"+file.path+":"),shared(module(file.path)),out(file,"native-swift"),budget(32u<<20) {
        for (auto& token:tokens) if (token.text.size()>1024) throw Invalid{};
        static const Names kinds{"actor","class","struct","protocol","enum"};
        for (size_t i=0;i+1<tokens.size();i=next(i))
            if (kinds.contains(at(i)) && !visible(i)) types.insert(at(i+1));
    }
    Facts run() {
        scope(0,tokens.size(),{},true);
        for (const auto& fn:functions) emit(fn);
        return out.finish();
    }
};
}

namespace ct {
Facts scan_swift(const File& file) {
    try { return swift::Scanner(file).run(); }
    catch (const modern::Invalid&) {}
    catch (const symbols::Invalid&) {}
    Facts failed;
    failed.errors=1;
    return failed;
}
}
