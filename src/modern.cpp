// Native lexical candidates. No source loading, build discovery or compiler calls.
#include "modern_grouped.hpp"
#include "contracts/rust.hpp"
#include "facts.hpp"
#include "wire.hpp"
#include <algorithm>
#include <deque>
#include <unordered_map>
#include <unordered_set>

namespace ct::modern {
using Names=std::unordered_set<View>;
using Keys=std::unordered_set<String>;
using Bindings=std::unordered_map<View,String>;
struct Format { View suffix,name; Lang language; };

// Keep extension routing identical for directory discovery and streamed facts.
static Format format(View path) {
    static constexpr Format formats[]={
        {".rs","native-rust",Lang::rust},{".kt","native-kotlin",Lang::kotlin},
        {".kts","native-kotlin",Lang::kotlin},{".php","native-php",Lang::php},
        {".dart","native-dart",Lang::dart},{".swift","native-swift",Lang::swift},
        {".groovy","native-groovy",Lang::groovy},{".scala","native-scala",Lang::scala}};
    for (auto f:formats) if (path.ends_with(f.suffix)) return f;
    return {{},{},Lang::unknown};
}

struct Args {
    Id minimum=0,maximum=0;
    Names shadows;
    Bindings typed;
};

// Gather declarations first so a later member or private function can shadow
// an import. Only published Rust and Kotlin names get cross-file keys.
class Scanner {
    const File& file;
    const Lang lang;
    const String provider, local;
    const std::vector<Token> tokens;
    String package,crate;
    Names modules,objects;
    Bindings imports;
    Keys provided,needed,declared,rustMethods;
    std::vector<Function> functions;
    std::deque<String> implOwners;
    std::unordered_map<View,View> implTypes;
    Writer declarations,references;
    Facts facts;
    size_t remaining=32*1024*1024;

    View at(Index i) const { return i<tokens.size() ? tokens[i].text : View{}; }
    bool word(Index i) const { return !at(i).empty() && first(at(i).front()); }
    Index next(Index i) const { return i<tokens.size() && tokens[i].end!=none ? tokens[i].end+1 : i+1; }

    // Bound amplification from long paths, owners, imports and repeated receivers.
    void charge(size_t bytes) {
        if (bytes>remaining) throw Invalid{};
        remaining-=bytes;
    }

    // A bounded lookahead avoids scanning a file tail for each comparison.
    Index angles(Index i,Index limit) const {
        if (at(i)!="<") return i;
        unsigned depth=0;
        for (Index j=i;j<limit && j-i<128;j=next(j)) {
            if (at(j)=="<") ++depth;
            if (at(j)==">" && --depth==0) return j+1;
            if (at(j)==";" || at(j)=="{") break;
        }
        return i;
    }

    // Scala applies type arguments in brackets. Other providers retain
    // their existing bounded angle-bracket syntax.
    Index type_arguments(Index i,Index end) const {
        if (lang==Lang::scala && at(i)=="[") return next(i);
        return angles(i,end);
    }

    // A generic call inside another argument may contain top-level type
    // commas. Demand a following argument list and adjacency (or Rust ::)
    // to distinguish likely type arguments from two ordinary comparisons.
    Index argument_angles(Index i,Index end,bool declaration) const {
        if (declaration) return angles(i,end);
        if (lang==Lang::php || lang==Lang::scala) return i;
        if (lang==Lang::rust) {
            if (at(i-1)!="::" || !word(i-2)) return i;
        } else if (!word(i-1) || at(i-1).data()+at(i-1).size()!=at(i).data()) return i;
        auto after=angles(i,end);
        return after<end && at(after)=="(" ? after : i;
    }

    // Derive a lexical Rust crate boundary from src/, lib.rs, main.rs and mod.rs.
    // Without a src directory, sibling files still share their immediate parent.
    void rust_path() {
        View path=file.path;
        auto src=path.rfind("/src/");
        Index cut=path.rfind('/')+1;
        if (src!=View::npos) cut=src+5;
        else if (path.starts_with("src/")) cut=4;
        crate="rs:crate:"+String(path.substr(0,cut))+":";
        path.remove_prefix(cut);
        auto leaf=path.substr(path.rfind('/')+1);
        path.remove_suffix(leaf=="lib.rs" || leaf=="main.rs" || leaf=="mod.rs" ? leaf.size() : 3);
        package=crate;
        for (char c:path) {
            if (c=='/') package+="::";
            else package+=c;
        }
        if (!path.empty() && !path.ends_with('/')) package+="::";
    }

    // A duplicate import stays ambiguous. Braced imports and wildcards do
    // not authorize lookup by an unrelated global name.
    void imported(View name,String key) {
        charge(key.size());
        auto [it,added]=imports.emplace(name,std::move(key));
        if (!added) it->second.clear();
    }

    // Accept explicit crate/self paths and aliases for named free functions.
    void rust_import(Index i) {
        if ((at(i)!="crate" && at(i)!="self") || at(i+1)!="::") return;
        String key=at(i)=="crate" ? crate : package;
        i+=2;
        while (word(i) && at(i+1)=="::") {
            if (key.size()>8192) throw Invalid{};
            key+=String(at(i))+"::";
            i+=2;
        }
        if (!word(i)) return;
        auto name=at(i);
        key+=name;
        if (at(i+1)=="as" && word(i+2)) { name=at(i+2); i+=2; }
        if (at(i+1)==";") imported(name,std::move(key));
    }

    // Top-level package and imports use simple dotted identifiers only.
    void kotlin_path(Index i,bool declaration) {
        if (!word(i)) return;
        String key="kt:package:";
        while (at(i+1)=="." && word(i+2)) {
            if (key.size()>8192) throw Invalid{};
            key+=String(at(i))+".";
            i+=2;
        }
        key+=at(i);
        if (at(i+1)==".") return;
        if (declaration) package=key+".";
        else imported(at(i+1)=="as" && word(i+2) ? at(i+2) : at(i),std::move(key));
    }

    // No import or module directive inside a function affects file scope.
    void context() {
        if (lang==Lang::rust) rust_path();
        if (lang==Lang::kotlin) package="kt:package:";
        if (lang!=Lang::kotlin && lang!=Lang::rust) return;
        for (Index i=0;i<tokens.size();i=next(i)) {
            if (lang==Lang::kotlin && (at(i)=="package" || at(i)=="import"))
                kotlin_path(i+1,at(i)=="package");
            if (lang==Lang::rust && at(i)=="use") rust_import(i+1);
            if (lang==Lang::rust && at(i)=="mod" && word(i+1)) modules.insert(at(i+1));
        }
    }

    // Only direct pub/pub(crate) and non-private Kotlin declarations are exposed.
    bool visible(Index start) const {
        if (lang==Lang::rust) {
            while (at(start-1)=="async" || at(start-1)=="unsafe" || at(start-1)=="const") --start;
            return at(start-1)=="pub" || (at(start-1)==")" && at(start-2)=="crate" &&
                   at(start-3)=="(" && at(start-4)=="pub");
        }
        if (lang!=Lang::kotlin) return false;
        static const Names flags{"inline","suspend","tailrec","operator","override","infix","open","final","data","sealed","abstract"};
        while (flags.contains(at(start-1))) --start;
        return at(start-1)!="private" && at(start-1)!="protected";
    }

    // Expression-bodied definitions normally end at a semicolon or newline.
    Index expression_end(Index begin,Index limit) const {
        Index i=begin;
        while (i<limit && at(i)!=";") {
            if (i!=begin && tokens[i].breakBefore && at(i)!="." && at(i)!="?." &&
                at(i-1)!="." && at(i-1)!="+" && at(i-1)!="=") break;
            i=next(i);
        }
        return i;
    }

    // A required interface method owns an empty range. In Kotlin and Scala
    // the next declaration or closing brace may replace the semicolon.
    bool body(Function& fn,Index limit,bool contract) const {
        Index start=next(fn.open);
        bool implicitEnd=contract && (lang==Lang::kotlin || lang==Lang::scala);
        Index i=start;
        for (;i<limit && i-start<128;i=next(i)) {
            if ((contract && at(i)==";") ||
                (implicitEnd && (at(i)=="fun" || at(i)=="def" || at(i)=="val" || at(i)=="var" ||
                                 at(i)=="override" || at(i)=="class" || at(i)=="object"))) {
                fn.begin=fn.end=i;
                return true;
            }
            if (at(i)=="{") {
                fn.begin=i+1;
                fn.end=tokens[i].end;
                return true;
            }
            if ((at(i)=="=" && (lang==Lang::kotlin || lang==Lang::scala)) ||
                (at(i)=="=>" && lang==Lang::dart)) {
                fn.begin=i+1;
                fn.end=expression_end(fn.begin,limit);
                return fn.begin<fn.end;
            }
            if (at(i)==";" || at(i)=="=" || at(i)=="fun" || at(i)=="fn" || at(i)=="def" ||
                at(i)=="class" || at(i)=="function" || at(i)=="func") break;
        }
        if (implicitEnd && i==limit) {
            fn.begin=fn.end=limit;
            return true;
        }
        return false;
    }

    // Distinguish explicit language keywords from the typed declaration forms
    // used by Dart and Groovy. Unknown extension receivers are not free functions.
    Index definition(Index i,Index end,Function& fn,bool contract=false) const {
        Index name=i+1;
        switch (lang) {
        case Lang::rust: if (at(i)!="fn") return i; break;
        case Lang::kotlin: if (at(i)!="fun") return i; name=angles(name,end); break;
        case Lang::php: if (at(i)!="function") return i; if (at(name)=="&") ++name; break;
        case Lang::scala: if (at(i)!="def") return i; break;
        case Lang::groovy:
        case Lang::dart:
            if (!(word(i-1) || at(i-1)==">" || at(i-1)=="?") ||
                at(i-1)=="new" || at(i-1)=="return" || at(i-1)=="class") return i;
            name=i;
            break;
        default: return i;
        }
        if (!word(name)) return i;
        auto open=type_arguments(name+1,end);
        if (at(open)!="(") return i;
        fn.name=name;
        fn.open=open;
        if (!body(fn,end,contract)) return i;
        return fn.end+(at(fn.end)=="}");
    }

    // Only a receiver in the first argument position permits method syntax.
    // A type path such as value: self::Input is an ordinary parameter.
    bool rust_receiver(Index open) const {
        Index i=open+1;
        while (at(i)=="#" && at(i+1)=="[") i=next(i+1);
        if (at(i)=="&") {
            ++i;
            if (i<tokens[open].end && at(i).empty()) ++i; // lifetime
        }
        if (at(i)=="mut") ++i;
        return at(i)=="self" && at(i+1)!="::";
    }

    // Only declarations found by the outer scope walk participate in lookup.
    Index routine(Index i,Index end,View owner,bool exposed,bool singleton,bool contract) {
        Function fn{};
        Index after=definition(i,end,fn,contract);
        if (after==i) return i;
        charge(file.path.size()+owner.size()+at(fn.name).size()+64);
        fn.owner=owner;
        fn.exposed=exposed && visible(i);
        fn.singleton=singleton;
        functions.push_back(fn);
        auto key=member(owner,at(fn.name));
        if (lang==Lang::rust && !owner.empty() && !singleton && rust_receiver(fn.open)) {
            charge(key.size()+32);
            rustMethods.insert(key);
        }
        declared.insert(std::move(key));
        return after;
    }

    // An inner declaration is not a call and does not lend its body to the
    // enclosing function. Its name can still hide a file-level declaration.
    Index nested(Index i,Index end,Args* outer=nullptr) const {
        if (!word(i)) return i;
        Function inner{};
        auto after=definition(i,end,inner);
        if (after>i && outer) {
            outer->shadows.insert(at(inner.name));
            outer->typed.erase(at(inner.name));
        }
        return after;
    }

    // Omit lifetimes and preserve type paths. Avoid embedding expressions,
    // literals or arbitrarily large instantiations in a method signature.
    bool append_type(String& label,Index begin,Index end) const {
        for (Index i=begin;i<end;++i) {
            auto token=at(i);
            if (token.empty()) continue;
            if (label.size()+token.size()>1024) return false;
            if (!word(i) && token!="::" && token!="<" && token!=">" && token!="," && token!="&")
                return false;
            label+=token;
            if (token=="mut") label+=' ';
        }
        return true;
    }

    // Isolate a named trait implementation from inherent methods and
    // implementations of other traits. Only Self and self use this owner.
    View impl_owner(Index trait,Index end) {
        Index name=trait;
        while (name+2<end && at(name+1)=="::" && word(name+2)) name+=2;
        Index separator=angles(name+1,end);
        if (at(separator)!="for") return {};
        Index type=separator+1;
        if (!word(type) || at(type+1)=="::") return {};
        Index tail=angles(type+1,end);
        if (tail!=end && at(tail)!="where") return {};
        String label="<";
        if (!append_type(label,type,tail)) return {};
        label+=" as ";
        if (!append_type(label,trait,separator)) return {};
        label+='>';
        if (label.size()>1024) return {};
        charge(label.size()+96);
        View owner=implOwners.emplace_back(std::move(label));
        implTypes.emplace(owner,at(type));
        return owner;
    }

    // Traverse class-like declarations only. Function bodies and nested
    // statement blocks are skipped during the declaration pass.
    void scope(Index i,Index end,View owner,bool exposed,bool singleton,bool contract=false) {
        static const Names classes{"class","interface","struct","enum","object","extension","trait"};
        while (i<end) {
            bool impl=lang==Lang::rust && at(i)=="impl";
            bool mod=lang==Lang::rust && at(i)=="mod";
            bool rustTrait=lang==Lang::rust && at(i)=="trait";
            if ((impl || mod || rustTrait || (lang!=Lang::rust && classes.contains(at(i)))) && owner.empty()) {
                Index type=impl ? angles(i+1,end) : i+1;
                Index j=type+1;
                bool trait=false;
                while (j<end && j-i<128 && at(j)!="{" && at(j)!=";" && at(j)!="=" &&
                       at(j)!="fun" && at(j)!="fn" && at(j)!="class") {
                    trait|=at(j)=="for";
                    j=next(j);
                }
                if (word(type) && j<end && at(j)=="{") {
                    bool object=at(i)=="object" || mod;
                    if (object) objects.insert(at(type));
                    bool required=rustTrait ||
                        (at(i)=="interface" && (lang==Lang::php || lang==Lang::kotlin)) ||
                        (at(i)=="trait" && lang==Lang::scala);
                    View label=at(type);
                    if (impl && trait) label=impl_owner(type,j);
                    if (!label.empty()) scope(j+1,tokens[j].end,label,mod || visible(i),object,required);
                    i=next(j);
                    continue;
                }
            }
            Index after=word(i) ? routine(i,end,owner,exposed,singleton,contract) : i;
            i=after>i ? after : next(i);
        }
    }

    // File-local keys distinguish free functions, type methods and object members.
    String member(View owner,View name) const {
        String key=owner.empty() ? String(name) : String(owner)+"#"+String(name);
        // PHP function and method keys are ASCII case-insensitive. Variable
        // spellings and the public source label retain their original case.
        if (lang==Lang::php)
            for (auto& c:key) if (c>='A' && c<='Z') c=char(c+32);
        return key;
    }

    // Register the current local ordinal before emitting sites. The common
    // resolver verifies arity and rejects multiple applicable declarations.
    void advertise(const String& key,Id id,const Args& args) {
        charge(key.size()+16);
        provided.insert(key);
        declarations.number(id);
        declarations.text(key);
        declarations.number(args.minimum);
        declarations.number(args.maximum);
    }

    // Only simple, unambiguous parameter types contribute receiver keys.
    // Non-Kotlin nominal methods are currently visible in their own file.
    void parameter(Args& args,Index i,Index end) {
        if (at(i)=="mut" || at(i)=="vararg") ++i;
        if (at(i)=="&") ++i;
        Index name=i,type=end,after=end;
        if (lang==Lang::groovy || lang==Lang::dart || lang==Lang::php) {
            if (lang==Lang::php && at(i)=="?") ++i;
            if (at(i)=="final") ++i;
            for (auto j=i;j<end && at(j)!="=";j=next(j))
                if (word(j)) name=j;
            after=angles(i+1,end);
            if (lang==Lang::dart && at(after)=="?") ++after;
            if (after==name) type=i;
            after=name+1;
        } else if (at(i+1)==":") {
            type=i+2;
            if (lang==Lang::rust && at(type)=="&") {
                ++type;
                if (at(type)=="mut") ++type;
            }
            after=type_arguments(type+1,end);
            if (lang==Lang::kotlin && at(after)=="?") ++after;
        }
        if (!word(name)) return;
        args.shadows.insert(at(name));
        if (type>=end || !word(type) || (after!=end && at(after)!="=")) return;
        String key;
        if (lang==Lang::kotlin) {
            auto imported=imports.find(at(type));
            key=imported==imports.end() ? package+String(at(type)) : imported->second;
        } else {
            if (at(type)=="def" || at(type)=="dynamic" || at(type)=="var") return;
            key=local+member({},at(type));
        }
        charge(key.size());
        args.typed.emplace(at(name),std::move(key));
    }

    // Count commas only in the current argument list. Rust self is implicit
    // in method syntax. Defaults and rest parameters widen lexical arity.
    Args arguments(Index open,bool declaration) {
        Args args;
        Index end=tokens[open].end;
        for (Index i=open+1;i<end;) {
            Index j=i;
            bool optional=false,rest=false;
            while (j<end && at(j)!=",") {
                if (at(j)=="<") {
                    auto after=argument_angles(j,end,declaration);
                    if (after!=j) { j=after; continue; }
                }
                optional|=at(j)=="=";
                rest|=at(j)=="vararg" || (at(j)=="." && at(j+1)=="." && at(j+2)==".");
                j=next(j);
            }
            if (j>i && !(declaration && lang==Lang::rust && i==open+1 && rust_receiver(open))) {
                if (!optional && !rest) ++args.minimum;
                if (args.maximum!=UINT32_MAX) ++args.maximum;
                if (rest) args.maximum=UINT32_MAX;
                if (declaration) parameter(args,i,j);
            }
            i=j+1;
        }
        return args;
    }

    // In a Rust trait implementation an applicable inherent method takes
    // precedence over a same-named trait member for self and Self calls.
    String receiver_key(View owner,View name,bool instance) const {
        if (lang==Lang::rust && owner.starts_with("<")) {
            auto type=implTypes.find(owner);
            const auto& candidates=instance ? rustMethods : declared;
            if (type!=implTypes.end() && candidates.contains(member(type->second,name)))
                owner=type->second;
        }
        return local+member(owner,name);
    }

    // A qualified path must start with a known module, crate, self or an
    // explicitly imported alias. Keep nested module paths intact.
    String rust_member(const Function& fn,Index i) const {
        if (!word(i-2)) return {};
        Index root=i-2;
        while (at(root-1)=="::" && word(root-2)) root-=2;
        View base=at(root),name=at(i);
        if (root==i-2) {
            if (base=="Self" && !fn.owner.empty()) return receiver_key(fn.owner,name,false);
            if (base=="self") return local+member(fn.singleton ? fn.owner : View{},name);
            if (declared.contains(member(base,name)) && !modules.contains(base))
                return local+member(base,name);
        }
        String key;
        if (base=="crate") key=crate;
        else if (base=="self") key=package;
        else if (modules.contains(base)) key=package+String(base)+"::";
        else {
            auto it=imports.find(base);
            if (it==imports.end() || it->second.empty()) return {};
            key=it->second+"::";
        }
        for (Index j=root+2;j<i;j+=2) key+=String(at(j))+"::";
        return key+String(name);
    }

    // Direct and member calls carry a scoped lookup key even if the target
    // will only arrive in a later delta. Do not search globally by spelling.
    String lookup(const Function& fn,const Args& args,Index i) const {
        View name=at(i),op=at(i-1);
        if (lang==Lang::rust && op=="::") return rust_member(fn,i);
        if (op=="." || op=="?." || op=="::" || op=="->") {
            // Strip only the language's postfix assertion or null-safe
            // operator. Never use the final field of a chain as a parameter.
            Index object=i-2;
            if (lang==Lang::kotlin && op=="." && at(object)=="!" && at(object-1)=="!") object-=2;
            if (lang==Lang::dart && op=="." && at(object)=="!") --object;
            if (lang==Lang::php && op=="->" && at(object)=="?") --object;
            if (!word(object) || at(object-1)=="." || at(object-1)=="?." ||
                at(object-1)=="::" || at(object-1)=="->") return {};
            auto receiver=at(object);
            if (!fn.owner.empty() && (receiver=="self" || receiver=="this" || receiver=="$this" || receiver=="static"))
                return receiver_key(fn.owner,name,true);
            auto type=args.typed.find(receiver);
            if (type!=args.typed.end() && !type->second.empty()) return type->second+"#"+member({},name);
            if (args.shadows.contains(receiver)) return {};
            if (objects.contains(receiver)) return local+member(receiver,name);
            if (lang==Lang::kotlin) {
                auto alias=imports.find(receiver);
                if (alias!=imports.end() && !alias->second.empty()) return alias->second+"."+String(name);
            }
            return {};
        }
        if (args.shadows.contains(name) || (lang==Lang::php && name.starts_with('$'))) return {};
        if (!fn.owner.empty() && lang!=Lang::php && (lang!=Lang::rust || fn.singleton) &&
            declared.contains(member(fn.owner,name))) return local+member(fn.owner,name);
        if (lang==Lang::php) return local+member({},name);
        if (declared.contains(String(name))) return local+String(name);
        if (auto alias=imports.find(name);alias!=imports.end()) return alias->second;
        if (lang==Lang::kotlin) return package+String(name);
        return local+String(name);
    }

    // A local binding can hide a function or typed parameter. Avoid guessing
    // which lexical lifetime a later reference belongs to.
    void shadows(const Function& fn,Args& args) const {
        for (Index i=fn.begin;i<fn.end;++i) {
            auto after=nested(i,fn.end,&args);
            if (after>i) { i=after-1; continue; }
            if (!word(i)) continue;
            auto prev=at(i-1);
            // A named argument is a label, not a binding that could hide a
            // matching function or erase a receiver's declared type.
            if ((lang==Lang::kotlin || lang==Lang::scala) &&
                (prev=="(" || prev==",") && at(i+1)=="=") continue;
            if (prev=="let" || prev=="val" || prev=="var" || prev=="mut" || prev=="def" ||
                prev=="fun" || prev=="fn" || prev=="func" || prev=="final" || at(i+1)=="=") {
                args.shadows.insert(at(i));
                args.typed.erase(at(i));
            }
        }
    }

    // Inspect expression arguments of common Rust macros without expanding
    // their definitions. Arbitrary custom token trees remain opaque.
    bool expression_macro(Index name) const {
        static const Names expressions{"assert","assert_eq","assert_ne","debug_assert",
            "debug_assert_eq","debug_assert_ne","format","format_args","print","println",
            "eprint","eprintln","write","writeln","vec","matches","dbg","panic"};
        return expressions.contains(at(name)) && at(name-1)!="::";
    }

    // Exclude control constructs. Repeated calls retain
    // their own physical coordinates and independent resolution decisions.
    void calls(const Function& fn,Id id,const Args& args) {
        static const Names skip{"if","when","while","for","switch","catch","return","throw",
            "function","fun","fn","func","def","try","match","super","new","synchronized","assert"};
        for (Index i=fn.begin;i<fn.end;++i) {
            if (lang==Lang::rust && at(i)=="!" && word(i-1) && i+1<fn.end && tokens[i+1].end!=none) {
                if (!expression_macro(i-1)) i=tokens[i+1].end;
                continue;
            }
            auto after=nested(i,fn.end);
            if (after>i) { i=after-1; continue; }
            if (!word(i) || skip.contains(at(i)) || at(i-1)=="new" || at(i-1)=="@") continue;
            Index open=i+1;
            if ((lang==Lang::rust || lang==Lang::dart) && at(open)==")") {
                auto argsOpen=syntax::grouped_call(tokens,i,fn.end);
                if (argsOpen!=i) open=argsOpen;
            }
            if (lang==Lang::rust && at(open)=="::" && at(open+1)=="<") ++open;
            open=type_arguments(open,fn.end);
            if (open>=fn.end) continue;
            Id arity=0;
            // Kotlin and Groovy combine parentheses and a trailing closure.
            // Scala accepts a single block argument but subsequent blocks
            // may apply to the result of the preceding argument list.
            bool trailing=lang==Lang::kotlin || lang==Lang::groovy;
            if (at(open)=="(") {
                arity=arguments(open,false).maximum;
                if (trailing && arity!=UINT32_MAX && next(open)<fn.end && at(next(open))=="{" &&
                    !tokens[next(open)].breakBefore) ++arity;
            } else if ((trailing || lang==Lang::scala) && at(open)=="{" && !tokens[open].breakBefore) {
                // A trailing lambda can be the only argument, e.g. runTest { ... }.
                static const Names blocks{"else","do","finally","init","object","class","interface"};
                if (blocks.contains(at(i)) || at(i-1)=="object" || at(i-1)=="class") continue;
                arity=1;
            } else continue;
            auto key=lookup(fn,args,i);
            charge(key.size()+at(i).size()+24);
            if (!key.empty()) needed.insert(key);
            references.number(id);
            references.number(tokens[i].line);
            references.number(tokens[i].column);
            references.text(at(i));
            references.text(key);
            references.number(arity);
        }
    }

    // No source slices survive this conversion to owned facts.
    void emit(const Function& fn) {
        auto args=arguments(fn.open,true);
        Id id=Id(facts.nodes.size());
        auto& t=tokens[fn.name];
        auto label=member(fn.owner,t.text);
        String signature;
        if (!fn.owner.empty()) { signature=fn.owner; signature+="#"; }
        signature+=t.text;
        signature+="("+std::to_string(args.minimum)+")";
        facts.nodes.push_back({file.path,t.line,t.column,String(t.text),fn.owner.empty() ? "function" : "method",
            std::move(signature),provider});
        advertise(local+label,id,args);
        if (fn.exposed) {
            if (fn.owner.empty()) advertise(package+String(t.text),id,args);
            else if (fn.singleton) {
                auto sep=lang==Lang::rust ? "::" : ".";
                advertise(package+String(fn.owner)+sep+String(t.text),id,args);
            } else if (lang==Lang::kotlin) advertise(package+label,id,args);
        }
        shadows(fn,args);
        calls(fn,id,args);
    }
public:
    Scanner(const File& f,Format fmt):file(f),lang(fmt.language),provider(fmt.name),
        local(provider+":"+f.path+":"),tokens(Lexer(f.text,lang).run()) {}

    // Deterministic metadata is independent of hash iteration or file order.
    Facts run() {
        context();
        scope(0,tokens.size(),{},true,false);
        for (auto& fn:functions) emit(fn);
        facts.declarations=std::move(declarations.data);
        facts.references=std::move(references.data);
        facts.provides.assign(provided.begin(),provided.end());
        facts.requires_keys.assign(needed.begin(),needed.end());
        if (lang==Lang::rust) rust_contracts(file,crate,tokens,functions,facts);
        std::sort(facts.provides.begin(),facts.provides.end());
        std::sort(facts.requires_keys.begin(),facts.requires_keys.end());
        return std::move(facts);
    }
};
}

namespace ct {
std::string modern_provider(std::string_view path) {
    return std::string(modern::format(path).name);
}

// A malformed file or resource limit invalidates all facts for that input.
Facts scan_modern(const File& file) {
    auto fmt=modern::format(file.path);
    if (fmt.language==modern::Lang::swift) return scan_swift(file);
    if (fmt.language==modern::Lang::unknown) throw std::invalid_argument("unsupported language");
    try { return modern::Scanner(file,fmt).run(); }
    catch (const modern::Invalid&) {
        Facts rejected;
        rejected.errors=1;
        return rejected;
    }
}
}
