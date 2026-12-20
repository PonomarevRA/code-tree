// Java source facts share the streaming lexer, arity binder and fact encoding
// with the other lexical providers. No project class loader or compiler runs.
#include "test_frameworks.hpp"
#include "methods.hpp"
#include "extra_lexer.hpp"
#include "facts.hpp"
#include "wire.hpp"
#include <algorithm>
#include <unordered_map>
#include <unordered_set>

namespace ct::java {
using namespace ct::extra;
using Names=std::unordered_set<View>;
using Bindings=std::unordered_map<View,String>;

struct Method {
    Index name,open,body,end;
    bool is_static,ctor,hidden,visible,subclass;
};

struct Class {
    View name;
    String owner,parent;
    bool visible,interface;
    Bindings fields;
    Names members;
    std::vector<Method> methods;
    Names nested_types{};
};

class Scanner {
    const File& file;
    Methods* methods;
    const std::vector<Token> tokens;
    String package;
    Bindings imports,statics;
    Facts facts;
    Writer declarations,references;
    std::unordered_set<String> exports,needs;
    size_t remaining=32*1024*1024;

    View at(Index i) const { return i<tokens.size() ? tokens[i].text : View{}; }
    bool word(Index i) const { return i<tokens.size() && !tokens[i].literal && initial(tokens[i].text[0]); }
    Index next(Index i) const {
        if (i<tokens.size() && tokens[i].mate!=none && tokens[i].mate>i) return tokens[i].mate+1;
        return i+1;
    }

    // Bound repeated qualified types and owner names independently of input bytes.
    void charge(size_t n) {
        if (n>remaining) throw Invalid{};
        remaining-=n;
    }

    // Jump over generics only where a type or explicit type argument is expected.
    Index angles(Index i,Index end) const {
        if (at(i)!="<") return i;
        int depth=0;
        for (Index j=i;j<end && j-i<256;++j) {
            if (at(j)=="<") ++depth;
            if (at(j)==">" && --depth==0) return j+1;
            if (at(j)==";" || at(j)=="{") break;
        }
        return i;
    }

    // Parse an unparameterized dotted name. Never include a quoted token in a key.
    String dotted(Index& i) const {
        String value;
        while (word(i)) {
            if (!value.empty()) value+='.';
            value+=at(i++);
            if (value.size()>4096) throw Invalid{};
            if (at(i)!="." || !word(i+1)) break;
            ++i;
        }
        return value;
    }

    // Annotations may have nested arguments and arrays of attribute values.
    Index annotations(Index i) const {
        while (at(i)=="@" && word(i+1) && at(i+1)!="interface") {
            ++i;
            dotted(i);
            if (at(i)=="(") i=next(i);
        }
        return i;
    }

    // Keep independent namespaces for explicit type and static member imports.
    // Conflicting imports are blocked. Star imports do not supply an exact target.
    Index header() {
        Index i=annotations(0);
        if (at(i)=="package") {
            package=dotted(++i);
            if (at(i)!=";") throw Invalid{};
            if (!package.empty()) package+='.';
            ++i;
        }
        while (at(i)=="import") {
            ++i;
            bool member=at(i)=="static";
            if (member) ++i;
            auto path=dotted(i);
            if (at(i)=="." && at(i+1)=="*") i+=2;
            else if (!path.empty()) {
                auto name=at(i-1);
                if (member) {
                    auto separator=path.rfind('.');
                    if (separator==none) throw Invalid{};
                    path.resize(separator);
                }
                auto& table=member ? statics : imports;
                auto [it,inserted]=table.emplace(name,path);
                if (!inserted && it->second!=path) it->second.clear();
            }
            if (at(i)!=";") throw Invalid{};
            ++i;
        }
        return i;
    }

    // A direct member type shadows imports and package types throughout its
    // enclosing class, including fields declared before the member type.
    void member_types(Index i,Index end,Class& cls) const {
        static const Names kinds{"class","interface","enum","record"};
        for (;i<end;i=next(i)) {
            if (kinds.contains(at(i)) && at(i-1)!="." && word(i+1))
                cls.nested_types.insert(at(i+1));
        }
    }

    // Explicit imports take precedence over a same-package candidate. No global
    // simple-name fallback, particularly for common utility and test classes.
    String qualify(View name,const Class& cls) const {
        auto dot=name.find('.');
        View first=name.substr(0,dot);
        if (first==cls.name) return cls.owner+String(name.substr(first.size()));
        if (cls.nested_types.contains(first)) return cls.owner+"."+String(name);
        auto found=imports.find(first);
        if (found!=imports.end()) {
            if (found->second.empty()) return {};
            return found->second+String(name.substr(first.size()));
        }
        if (dot!=none && !first.empty() && first.front()>='a' && first.front()<='z')
            return String(name);
        return package+String(name);
    }

    // Visibility and dispatch mode form separate buckets for the shared binder.
    // L is the declaring class, P its package, G an unrelated package,
    // and B an explicit super access from a subclass outside the package.
    String key(const Class& cls,View owner,View name,char mode,char access=0) const {
        if (owner.empty()) return {};
        if (!access) {
            bool local=owner.starts_with(package) && owner.find('.',package.size())==none;
            bool inner=owner.starts_with(cls.owner) && owner.size()>cls.owner.size() &&
                owner[cls.owner.size()]=='.' && cls.nested_types.contains(owner.substr(cls.owner.size()+1));
            access=owner==cls.owner || inner ? 'L' : local ? 'P' : 'G';
        }
        return String("java:")+access+mode+":"+String(owner)+"#"+String(name);
    }

    // Publish only those aliases permitted by the declaration's visibility.
    void advertise(const Class& cls,const Method& method,Id id,Id low,Id high) {
        auto alias=[&](char mode,char access) {
            auto k=key(cls,cls.owner,at(method.name),mode,access);
            charge(k.size()+16);
            exports.insert(k);
            declarations.number(id);
            declarations.text(k);
            declarations.number(low);
            declarations.number(high);
        };
        char mode=method.ctor ? 'C' : method.is_static ? 'S' : 'I';
        alias(mode,'L');
        if (!method.ctor) alias('U','L');
        if (!method.hidden) alias(mode,'P');
        if (method.visible && cls.visible) alias(mode,'G');
        if (method.subclass && cls.visible && !method.is_static) alias(mode,'B');
    }

    // Skip annotations, modifiers and type arguments before the declared name.
    // An unknown inferred type still shadows fields and imported class names.
    void variable(Index i,Index end,const Class& cls,Bindings& vars) {
        i=annotations(i);
        if (at(i)=="final") i=annotations(i+1);
        if (!word(i) || at(i)=="return" || at(i)=="throw" || at(i)=="new") return;
        String type=dotted(i);
        i=angles(i,end);
        bool array=at(i)=="[";
        while (at(i)=="[") i=next(i);
        if (at(i)=="...") { ++i; array=true; }
        if (i>=end || !word(i)) return;
        auto name=at(i++);
        if (i<end && at(i)!="=" && at(i)!=";" && at(i)!="," && at(i)!=":" &&
            at(i)!=")" && at(i)!="[") return;
        if (type=="var") {
            type.clear();
            if (at(i)=="=" && at(i+1)=="new") {
                Index j=i+2;
                type=dotted(j);
                j=angles(j,end);
                if (at(j)!="(" || at(next(j))==".") type.clear();
            }
        }
        String full;
        if (!array && at(i)!="[" && !type.empty()) full=qualify(type,cls);
        charge(full.size()+32);
        vars[name]=std::move(full);
    }

    // Split parameters or arguments at top-level commas. Parenthesized calls,
    // generic types, annotations and array initializers do not inflate arity.
    Id count(Index open,const Class& cls,Bindings* vars=nullptr) {
        Index end=tokens[open].mate;
        Id n=0;
        for (Index i=open+1;i<end;) {
            Index j=i;
            while (j<end && at(j)!=",") {
                Index k=angles(j,end);
                j=k==j ? next(j) : k;
            }
            if (vars) variable(i,j,cls,*vars);
            ++n;
            i=j+1;
        }
        return n;
    }

    // Look up a typed receiver in the nearest lexical block. Empty values
    // deliberately block guesses after a shadowing declaration.
    const String* receiver(const std::vector<Bindings>& scopes,const Class& cls,View name) const {
        for (auto it=scopes.rbegin();it!=scopes.rend();++it) {
            auto hit=it->find(name);
            if (hit!=it->end()) return &hit->second;
        }
        auto field=cls.fields.find(name);
        return field==cls.fields.end() ? nullptr : &field->second;
    }

    // Match a bounded type-argument list from its right edge. This serves
    // constructors and method calls with explicit type witnesses alike.
    Index before_types(Index end) const {
        if (at(end-1)==">") {
            Index limit=end>256 ? end-256 : 0;
            int depth=0;
            while (end>limit) {
                auto token=at(--end);
                if (token==">") ++depth;
                if (token=="<" && --depth==0) break;
            }
            if (depth) return none;
        }
        return end;
    }

    // Walk back from an argument list to the first token of new p.T<X>(...).
    // This also identifies anonymous subclasses whose bodies have a new caller.
    Index constructed(Index open) const {
        Index end=before_types(open);
        if (end==none || !end || !word(end-1)) return none;
        Index pos=end-1;
        while (pos>=2 && at(pos-1)=="." && word(pos-2)) pos-=2;
        return at(pos-1)=="new" ? pos : none;
    }

    // Bind explicit super only to the syntactic parent. Protected access
    // outside its package is available through super, never a generic variable.
    String parent_key(const Class& cls,View name,char mode) const {
        View owner=cls.parent;
        if (owner.empty()) return {};
        bool same=owner.starts_with(package) && owner.find('.',package.size())==none;
        return key(cls,owner,name,mode,same ? 'P' : 'B');
    }

    // Never guess a chained return type. A direct new T().method() does have
    // a known receiver, as do fields, parameters and explicit local types.
    String lookup(Index i,const Class& cls,const Method& method,const std::vector<Bindings>& scopes) const {
        View name=at(i);
        if (name=="this") return key(cls,cls.owner,cls.name,'C');
        if (name=="super") {
            View parent=cls.parent;
            return parent_key(cls,parent.substr(parent.rfind('.')+1),'C');
        }
        // In receiver.<T,U>method(args), preserve the physical method
        // coordinate while resolving the qualifier before the type list.
        Index types=before_types(i);
        Index access=types!=none && at(types-1)=="." ? types : i;
        Index first=access;
        while (first>=2 && at(first-1)=="." && word(first-2)) first-=2;
        if (at(first-1)=="new") {
            Index pos=first;
            return key(cls,qualify(dotted(pos),cls),name,'C');
        }
        if (at(access-1)!=".") {
            auto imported=statics.find(name);
            if (!cls.members.contains(name) && imported!=statics.end())
                return key(cls,imported->second,name,'S');
            return key(cls,cls.owner,name,method.is_static ? 'S' : 'U');
        }
        Index obj=access-2;
        if (at(obj)==")") {
            Index pos=constructed(tokens[obj].mate);
            if (pos!=none) return key(cls,qualify(dotted(pos),cls),name,'I');
            // Parentheses around a single expression retain its binding.
            auto target=receiver_name(tokens,obj);
            if (target==none) return {};
            if (at(target)=="this" && !method.is_static) return key(cls,cls.owner,name,'U');
            if (auto type=receiver(scopes,cls,at(target))) return key(cls,*type,name,'I');
            return {};
        }
        if (!word(obj) || at(first-1)==".") return {};
        if (at(first)=="super") {
            if (method.is_static || first!=obj) return {};
            return parent_key(cls,name,'I');
        }
        if (at(first)=="this") {
            if (method.is_static) return {};
            if (first==obj) return key(cls,cls.owner,name,'U');
            if (first+2!=obj) return {};
            auto field=cls.fields.find(at(obj));
            return field==cls.fields.end() ? String{} : key(cls,field->second,name,'I');
        }
        if (auto type=receiver(scopes,cls,at(first))) {
            if (obj!=first) return {};
            return key(cls,*type,name,'I');
        }
        auto object=at(obj);
        if (!(object.front()>='A' && object.front()<='Z') && !imports.contains(object)) return {};
        String owner;
        for (Index j=first;j<=obj;++j) {
            owner+=at(j);
            if (owner.size()>4096) throw Invalid{};
        }
        return key(cls,qualify(owner,cls),name,'S');
    }

    // Preserve unknown sites. Nested anonymous classes and block lambdas
    // execute in a different caller and must not create edges on this method.
    void calls(const Class& cls,const Method& method,Id caller,Bindings params) {
        static const Names skip{"if","for","while","switch","try","catch","do","synchronized",
            "new","return","throw","assert","super","this","yield","case","instanceof"};
        std::vector<Bindings> scopes;
        scopes.push_back(std::move(params));
        for (Index i=method.body+1;i<method.end;++i) {
            if (at(i)=="@") { i=annotations(i); if (i>=method.end) break; }
            if (at(i)=="{") {
                bool anonymous=at(i-1)==")" && constructed(tokens[i-1].mate)!=none;
                if (anonymous || at(i-1)=="->") { i=next(i)-1; continue; }
                if (scopes.size()>=128) throw Invalid{};
                scopes.emplace_back();
                continue;
            }
            if (at(i)=="}") {
                if (scopes.size()>1) scopes.pop_back();
                continue;
            }
            bool delegated=method.ctor && i==method.body+1 && (at(i)=="this" || at(i)=="super");
            if (!word(i) || (!delegated && skip.contains(at(i)))) continue;
            View previous=at(i-1);
            if (previous=="{" || previous==";" || previous=="(" || previous=="}" || previous=="final")
                variable(i,method.end,cls,scopes.back());
            Index open=i+1;
            if (at(open)=="<") {
                open=angles(open,method.end);
                if (constructed(open)==none) continue;
            }
            if (at(open)!="(") continue;
            auto target=lookup(i,cls,method,scopes);
            charge(target.size()+at(i).size()+24);
            if (!target.empty()) needs.insert(target);
            references.number(caller);
            references.number(tokens[i].line);
            references.number(tokens[i].column);
            references.text(at(i));
            references.text(target);
            references.number(count(open,cls));
        }
    }

    // Abstract and interface declarations can be static analysis targets even
    // though their concrete runtime implementations remain unknown.
    void emit(const Class& cls,const Method& method) {
        Bindings params;
        Id n=count(method.open,cls,&params);
        bool rest=false;
        for (Index i=method.open+1;i<tokens[method.open].mate;i=next(i))
            if (at(i)=="...") rest=true;
        auto& token=tokens[method.name];
        Id id=Id(facts.nodes.size());
        String signature=cls.owner+"."+String(token.text)+"("+std::to_string(n)+")";
        charge(file.path.size()+signature.size()+token.text.size()+64);
        facts.nodes.push_back({file.path,token.line,token.column,String(token.text),
            method.ctor ? "constructor" : "method",std::move(signature),"native-java"});
        advertise(cls,method,id,n-Id(rest),rest ? UINT32_MAX : n);
        if (method.body>=method.end) return;
        auto analyze=[&]{ calls(cls,method,id,std::move(params)); };
        if (methods) {
            auto range=MethodRange::span(tokens[method.body],tokens[method.end]);
            methods->collect(id,range,references,needs,remaining,analyze);
        } else analyze();
    }

    // Enum constants may implement methods in separate anonymous subclasses.
    // Treat constructor arguments as a unit, including lambdas or array literals.
    Index enum_constants(Index i,Index end,const Class& cls,unsigned depth) {
        while (i<end && at(i)!=";") {
            i=annotations(i);
            if (!word(i)) break;
            View name=at(i++);
            if (at(i)=="(") i=next(i);
            if (at(i)=="{") {
                String owner=cls.owner+"."+String(name);
                if (owner.size()>4096) throw Invalid{};
                Class constant{name,owner,cls.owner,false,false,{},{},{}};
                scope(i+1,tokens[i].mate,constant,depth+1);
                i=next(i);
            }
            if (at(i)!=",") break;
            ++i;
        }
        // Unsupported syntax in one entry cannot make later constants into fields.
        while (i<end && at(i)!=";") i=next(i);
        return i;
    }

    // Collect fields and member names before scanning any method bodies so a
    // later field or method can shadow a receiver or static import.
    void scope(Index i,Index end,Class& cls,unsigned depth) {
        static const Names types{"class","interface","enum","record"};
        static const Names modifiers{"public","protected","private","static","final","abstract",
            "default","native","strictfp","synchronized","sealed","transient","volatile"};
        if (depth>80) throw Invalid{};
        if (!cls.name.empty()) member_types(i,end,cls);
        while (i<end) {
            bool hidden=false,visible=cls.interface,is_static=false,subclass=false;
            i=annotations(i);
            while (modifiers.contains(at(i))) {
                hidden|=at(i)=="private";
                visible|=at(i)=="public";
                is_static|=at(i)=="static";
                subclass|=at(i)=="protected";
                i=annotations(i+1);
            }
            if (at(i)=="@" && at(i+1)=="interface") ++i;
            if (types.contains(at(i)) && word(i+1)) {
                Index open=i+2;
                while (open<end && at(open)!="{" && at(open)!=";") open=next(open);
                if (open>=end || at(open)!="{") { i=open+1; continue; }
                View name=at(i+1);
                String owner=cls.name.empty() ? package+String(name) : cls.owner+"."+String(name);
                if (owner.size()>4096) throw Invalid{};
                Class nested{name,owner,{},cls.visible && visible && !hidden,at(i)=="interface",{},{},{}};
                // Skip type-parameter bounds before looking for the class's extends clause.
                Index base=angles(i+2,open);
                if (at(i)=="class" && at(base)=="extends" && word(base+1)) {
                    auto pos=base+1;
                    nested.parent=qualify(dotted(pos),nested);
                }
                Index begin=open+1,close=tokens[open].mate;
                if (at(i)=="enum") begin=enum_constants(begin,close,nested,depth+1);
                scope(begin,close,nested,depth+1);
                i=close+1;
                continue;
            }
            Index j=i,open=none;
            bool field=false;
            while (j<end && at(j)!=";" && at(j)!="{") {
                if (at(j)=="=") field=true;
                if (!field && at(j)=="(" && j>i && word(j-1) && open==none) open=j;
                j=next(j);
            }
            if (!cls.name.empty() && open!=none && j<end && !field) {
                Index stop=at(j)=="{" ? tokens[j].mate : j;
                bool constructor=at(open-1)==cls.name && angles(i,open)==open-1;
                if (!constructor) cls.members.insert(at(open-1));
                cls.methods.push_back({open-1,open,j,stop,is_static,constructor,hidden,
                                       visible && !hidden,(visible || subclass) && !hidden});
            } else if (!cls.name.empty() && j>i) variable(i,j,cls,cls.fields);
            i=j<end ? next(j) : end;
        }
        for (auto& method:cls.methods) emit(cls,method);
    }
public:
    Scanner(const File& f,Methods* cache):file(f),methods(cache),tokens(tokenize(f.text,Language::java,cache)) {}

    // Transfer only owned, deterministic facts after the file-local pass.
    Facts run(bool tests) {
        Class root{{},{},{},true,false,{},{},{}};
        scope(header(),tokens.size(),root,0);
        facts.declarations=std::move(declarations.data);
        facts.references=std::move(references.data);
        facts.provides.assign(exports.begin(),exports.end());
        facts.requires_keys.assign(needs.begin(),needs.end());
        std::sort(facts.provides.begin(),facts.provides.end());
        std::sort(facts.requires_keys.begin(),facts.requires_keys.end());
        if (tests) testing::annotations(file,facts,tokens,true);
        return std::move(facts);
    }
};
}

namespace ct {
// Discard partial declarations from a malformed or over-budget file.
Facts scan_java(const File& file,Methods* methods,bool tests) {
    try { return java::Scanner(file,methods).run(tests); }
    catch (const extra::Invalid&) {
        Facts error;
        error.errors=1;
        return error;
    }
}
}
