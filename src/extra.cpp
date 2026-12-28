// Source-free lexical candidates, including possible C++ overrides. No code execution.
#include "methods.hpp"
#include "extra_lexer.hpp"
#include "cpp_imports.hpp"
#include "cpp_hierarchy.hpp"
#include "context.hpp"
#include "objects.hpp"
#include "embedded.hpp"
#include "boards.hpp"
#include "lisp.hpp"
#include "hdl.hpp"
#include "design.hpp"
#include "ir/listings.hpp"
#include "wire.hpp"
#include "proof/index.hpp"
#include "scientific_index.hpp"
#include <map>
#include <algorithm>
#include <filesystem>
#include <unordered_map>
#include <unordered_set>

namespace ct::extra {
using Names=std::unordered_set<View>;
constexpr Id unlimited=UINT32_MAX;

static Language language(View path) {
    static const Names js{".js",".jsx",".mjs",".cjs"};
    static const Names ts{".ts",".tsx",".mts",".cts"};
    static const Names cpp{".c",".cc",".cpp",".cxx",".c++",".h",".hh",".hxx",".hpp"};
    auto dot=path.rfind('.');
    if (dot==none) return Language::unsupported;
    auto suffix=path.substr(dot);
    if (js.contains(suffix)) return Language::js;
    if (ts.contains(suffix)) return Language::ts;
    if (cpp.contains(suffix) || embedded::sketch(path)) return Language::cpp;
    if (suffix==".java") return Language::java;
    if (suffix==".go") return Language::go;
    return Language::unsupported;
}

// Use an extension-independent key only for explicit relative ES imports.
// The path is a lexical project identifier. Never open an imported file.
static String module(View path) {
    auto kind=language(path);
    if (kind==Language::js || kind==Language::ts) path=path.substr(0,path.rfind('.'));
    return String(path);
}

using Types=std::unordered_map<View,String>;

// An ES slot may be exposed through a named re-export of its owning class.
static View symbol(View key) {
    return key.starts_with("es:export:") ? key.substr(0,key.find('#')) : key;
}

// Walking from ct.pipeline.quote to ct.quote must use the same keys
// during invalidation and resolution. Never shorten an explicit qualifier.
static bool outer_cpp_key(String& key) {
    constexpr size_t prefix=sizeof("cpp:bare:")-1;
    auto last=key.rfind('.');
    if (last==String::npos || last<=prefix) return false;
    auto parent=key.rfind('.',last-1);
    if (parent==String::npos || parent<prefix) return false;
    key.erase(parent,last-parent);
    return true;
}

struct Params {
    Id minimum=0, maximum=0;
    Names shadows;
    Types typed;
    Names pointers,references;
};

struct Function {
    Index name, begin, end;
    String owner;
    View self;
    Params args;
    bool method=false;
    bool is_static=false;
    bool hidden=false;
    bool exported=false;
    bool default_export=false;
    Index go_params=none;
    bool callback=false;
};

// File-scoped two-stage collector. Imported bindings are gathered before walking
// bodies so a later module import is visible to an earlier function.
class Scanner {
    const File& file;
    const Language lang;
    const String provider;
    std::vector<Token> ts;
    const Project* config;
    std::vector<std::pair<Index,MacroForm>> local_macros;
    Methods* methods;
    embedded::Board board=embedded::Board::none;
    std::vector<embedded::Body> bodies;
    Writer modules;
    String scope_key;
    std::unordered_map<View,String> imports;
    std::unordered_map<View,String> namespaces;
    Names objects,type_only;
    struct NamespaceScope {
        String prefix;
        Names functions;
        const Params* locals=nullptr;
    };
    std::unordered_map<Index,Index> nested_ends;
    std::vector<std::pair<Id,Id>> callback_owners;
    ScriptArrows* arrows=nullptr;
    struct Factory { View type; Id minimum,maximum; };
    std::unordered_map<View,Factory> go_factories;
    std::vector<NamespaceScope> lexical;
    std::unordered_map<View,std::vector<View>> exported_as;
    std::vector<String> public_owners;
    Types fields;
    std::unordered_set<String> provides, dependencies;
    Names internal_names;
    CppImports cpp_imports;
    unsigned anonymous_depth=0;
    std::unordered_set<String> cpp_owners,cpp_derived;
    std::vector<String> cpp_scopes;
    Writer declarations, references;
    Facts facts;
    size_t budget=32*1024*1024;

    bool c_source() const { return provider=="native-c"; }
    bool script() const { return lang==Language::js || lang==Language::ts; }
    View at(Index i) const { return i<ts.size() ? ts[i].text : View{}; }
    bool word(Index i) const { return i<ts.size() && !ts[i].literal && initial(ts[i].text[0]); }

    // Jump over balanced groups when inspecting a declaration or argument list.
    Index next(Index i) const {
        if (i<ts.size() && ts[i].mate!=none && ts[i].mate>i) return ts[i].mate+1;
        return i+1;
    }

    // Bound lookahead on comparisons; only declaration callers opt in to
    // TS object type bounds with nested brace groups.
    Index angles(Index i,Index end,bool objectTypes=false) const {
        if (at(i)!="<") return i;
        int depth=0;
        for (Index j=i;j<end && j-i<128;++j) {
            if (at(j)=="<") ++depth;
            if (at(j)==">" && --depth==0) return j+1;
            if (at(j)=="{" && objectTypes && next(j)>j+1 && next(j)<=end) {
                j=next(j)-1;
                continue;
            }
            if (at(j)==";" || at(j)=="{") break;
        }
        return i;
    }

    // Bound expansion from repeating path or owner strings across many sites.
    void charge(size_t bytes) {
        if (bytes>budget) throw Invalid{};
        budget-=bytes;
    }

    // Only normalize explicit relative specifiers composed of plain path segments.
    // Record resolved module spellings independently of named imports.
    String imported_path(Index spec,const String& path) {
        if (config && !path.empty()) {
            charge(path.size()+24);
            modules.text("imports");
            modules.text(path);
            modules.number(ts[spec].line);
            modules.number(ts[spec].column);
        }
        return path.empty()?String{}:"es:export:"+path+":";
    }

    String relative(Index spec) {
        if (spec>=ts.size() || !ts[spec].literal) return {};
        auto value=at(spec);
        if (value.size()<3 || (value[0]!='\'' && value[0]!='"')) return {};
        value=value.substr(1,value.size()-2);
        if (value.size()>1024) return {};
        if (!value.starts_with("./") && !value.starts_with("../"))
            return config?imported_path(spec,resolve_alias(*config,value)):String{};
        for (char c:value)
            if (!initial(c) && !digit(c) && c!='-' && c!='.' && c!='/') return {};
        auto path=(std::filesystem::path(file.path).parent_path()/value).lexically_normal();
        auto target=path.generic_string();
        if (target.starts_with("../") || target==".." || target.empty()) return {};
        return imported_path(spec,module(target));
    }

    // Forwarders have no local vertex. Store a tagged declaration and
    // depend on the original export, including changes to its member slots.
    void forward(View alias,View remote) {
        String key="es:export:"+module(file.path)+":"+String(alias);
        charge(key.size()+remote.size()+12);
        declarations.number(unlimited);
        declarations.text(key);
        declarations.text(remote);
        provides.insert(key);
        dependencies.emplace(remote);
    }

    // Export lists can precede or follow a declaration. A re-export from
    // another module must not expose a coincidentally named local function.
    void es_exports(Index i) {
        if (at(i+1)=="default" && word(i+2) && (at(i+3)==";" || i+3==ts.size()))
            exported_as[at(i+2)].push_back("default");
        if (at(i+1)!="{") return;
        auto after=next(i+1);
        bool external=at(after)=="from";
        String prefix=external ? relative(after+1) : String{};
        if (external && prefix.empty()) return;
        for (Index k=i+2;k<ts[i+1].mate;++k) {
            if (at(k)=="type" && word(k+1)) {
                while (k<ts[i+1].mate && at(k)!=",") ++k;
                continue;
            }
            if (!word(k)) continue;
            View name=at(k),alias=name;
            if (at(k+1)=="as" && word(k+2)) { alias=at(k+2); k+=2; }
            if (external) forward(alias,prefix+String(name));
            else exported_as[name].push_back(alias);
        }
    }

    // Handle named, default, and namespace ES imports, including "as" aliases.
    void es_imports() {
        for (Index i=0;i<ts.size();i=next(i)) {
            if (at(i)=="export") es_exports(i);
            if ((at(i)=="class" || at(i)=="namespace") && word(i+1)) objects.insert(at(i+1));
            if (at(i)!="import") continue;
            if (config && i+1<ts.size() && ts[i+1].literal) {
                relative(i+1);
                continue;
            }
            bool types=at(i+1)=="type" && at(i+2)!="from";
            Index j=i+1+types;
            View fallback;
            if (word(j)) {
                fallback=at(j++);
                if (at(j)==",") ++j;
            }
            Index group=j;
            if (at(j)=="{") j=next(j);
            else if (at(j)=="*" && at(j+1)=="as" && word(j+2)) j+=3;
            if (at(j)!="from") continue;
            auto prefix=relative(j+1);
            if (prefix.empty()) continue;
            if (!fallback.empty()) {
                charge(prefix.size());
                imports[fallback]=prefix+"default";
                if (types) type_only.insert(fallback);
            }
            if (at(group)=="*") {
                charge(prefix.size());
                namespaces[at(group+2)]=prefix;
                if (types) type_only.insert(at(group+2));
            }
            if (at(group)!="{") continue;
            for (Index k=group+1;k<ts[group].mate;++k) {
                bool typed=at(k)=="type" && word(k+1) && at(k+1)!="as";
                if (typed) ++k;
                if (!word(k)) continue;
                View remote=at(k),alias=remote;
                if (at(k+1)=="as" && word(k+2)) { alias=at(k+2); k+=2; }
                charge(prefix.size()+remote.size());
                imports[alias]=prefix+String(remote);
                if (typed || types) type_only.insert(alias);
            }
        }
    }

    // Go files share scope only within the same directory and package.
    // Sketch tabs share a translation unit within their own directory.
    void context() {
        if (script()) {
            es_imports();
            std::vector<std::pair<View,View>> aliases;
            for (auto& [name,public_names]:exported_as) {
                auto source=imports.find(name);
                if (source!=imports.end() && !type_only.contains(name))
                    for (auto alias:public_names) aliases.emplace_back(alias,source->second);
            }
            std::sort(aliases.begin(),aliases.end());
            for (auto [alias,remote]:aliases) forward(alias,remote);
        }
        scope_key=provider+":"+file.path+":";
        if (embedded::sketch(file.path))
            scope_key=embedded::sketch_scope(file.path);
        if (lang==Language::go && at(0)=="package" && word(1)) {
            auto dir=std::filesystem::path(file.path).parent_path().generic_string();
            scope_key=provider+":"+dir+":"+String(at(1))+":";
        }
    }

    // Accept a single named annotation or a direct constructor initializer.
    // A union, array or structural type supplies no unique member owner.
    String type_at(Index i) const {
        if (at(i)=="?" || at(i)=="!") ++i;
        bool declared=at(i)==":";
        if (!declared && !(at(i)=="=" && at(i+1)=="new")) return {};
        i+=declared ? 1 : 2;
        if (!word(i)) return {};
        String owner;
        if (at(i+1)=="." && word(i+2)) {
            auto ns=namespaces.find(at(i));
            if (ns==namespaces.end() || (!declared && type_only.contains(at(i)))) return {};
            owner=ns->second+String(at(i+2));
            i+=2;
        } else owner=object_key(at(i),declared);
        Index end=angles(i+1,ts.size());
        if (declared) {
            if (at(end)!="," && at(end)!=")" && at(end)!=";" && at(end)!="=") return {};
        } else {
            if (at(end)!="(") return {};
            end=next(end);
            if (at(end)!=";" && at(end)!="," && at(end)!=")" && at(end)!="}") return {};
        }
        return owner;
    }

    // Repeated bindings may shadow an earlier receiver. Suppress both.
    void bind_type(Types& types,Index name) {
        String key=type_at(name+1);
        charge(key.size()+16);
        auto [it,added]=types.emplace(at(name),std::move(key));
        if (!added) it->second.clear();
    }

    // Constructor parameter properties are also visible through this.
    Index parameter_name(Index i) const {
        while (at(i)=="private" || at(i)=="public" || at(i)=="protected" ||
               at(i)=="readonly" || at(i)=="override") ++i;
        return i;
    }

    // Collect fields before binding any method, even if the field follows its use.
    void field_types(Index i,Index end) {
        for (;i<end;i=next(i)) {
            if (!word(i)) continue;
            if (at(i)=="constructor" && at(i+1)=="(" && at(next(i+1))=="{") {
                for (Index j=i+2;j<ts[i+1].mate;j=next(j)) {
                    if (at(j-1)!="," && at(j-1)!="(") continue;
                    auto name=parameter_name(j);
                    if (name!=j && word(name)) bind_type(fields,name);
                }
            }
            if (at(i+1)==":" || at(i+1)=="=" || at(i+1)=="?" || at(i+1)=="!")
                bind_type(fields,i);
        }
    }

    // Angle brackets after a callee can introduce type arguments in C++
    // and TypeScript. C, Go and ordinary JS comparisons must remain separate.
    bool type_arguments() const {
        return lang==Language::ts || (lang==Language::cpp && !c_source());
    }

    // A comma between type arguments belongs to a nested invocation, not
    // to its outer call. Do not skip arbitrary relational expressions.
    Index generic_end(Index start,Index end,bool declaration) const {
        if (!type_arguments() || (!declaration && !word(start-1) && at(start-1)!="?.")) return start;
        Index after=angles(start,end);
        if (declaration || at(after)=="(" || (lang==Language::cpp && at(after)=="{")) return after;
        return start;
    }

    // Bind a simple nominal parameter, optionally qualified or passed by
    // reference or pointer. Reject callbacks, inferred types and arrays.
    void cpp_parameter(Params& args,Index start,Index name,Index end) {
        if (name>=end || (name+1!=end && at(name+1)!="=")) return;
        while (at(start)=="const" || at(start)=="volatile" || at(start)=="struct") ++start;
        bool absolute=at(start)=="::";
        if (absolute) ++start;
        if (start>=name || !word(start) || at(start)=="auto" || at(start)=="typename") return;
        String owner;
        for (;;) {
            if (!word(start) || owner.size()+at(start).size()>4096) return;
            owner+=String(at(start++))+".";
            if (at(start)!="::") break;
            ++start;
        }
        while (at(start)=="const" || at(start)=="volatile") ++start;
        bool pointer=at(start)=="*";
        bool reference=at(start)=="&";
        if (pointer) ++start;
        else if (at(start)=="&") {
            ++start;
            if (at(start)=="&") ++start;
        }
        if (start!=name) return;
        if (!absolute && owner.find('.')==owner.size()-1 && !cpp_scopes.empty())
            owner=cpp_scopes.back()+owner;
        charge(owner.size()+at(name).size());
        args.typed.emplace(at(name),std::move(owner));
        if (pointer) args.pointers.insert(at(name));
        if (reference) args.references.insert(at(name));
    }

    // Destructuring binds values, not object keys or default expressions.
    // Bail out on pathological nesting just as for nested declarations.
    void script_bindings(Index pattern,Names& names,unsigned depth=0) const {
        if (word(pattern)) { names.insert(at(pattern)); return; }
        if (at(pattern)!="{" && at(pattern)!="[") return;
        if (depth>=80) throw Invalid{};
        Index end=ts[pattern].mate;
        for (Index i=pattern+1;i<end;) {
            Index value=at(i)=="..." ? i+1 : i;
            if (at(pattern)=="{" && at(next(value))==":") value=next(value)+1;
            if (value<end) script_bindings(value,names,depth+1);
            while (i<end && at(i)!=",") i=next(i);
            ++i;
        }
    }

    // Count only top-level commas. Record lexical shadowing separately from arity.
    Params parameters(Index open,bool declaration) {
        Params args;
        Index end=ts[open].mate;
        for (Index i=open+1;i<end;) {
            bool optional=false,rest=false;
            Index limit=i;
            while (limit<end && at(limit)!=",") {
                optional |= at(limit)=="=" || (script() && at(limit)=="?");
                rest |= at(limit)=="...";
                if (at(limit)=="<") {
                    Index skip=generic_end(limit,end,declaration);
                    if (skip!=limit) { limit=skip; continue; }
                }
                limit=next(limit);
            }
            bool empty_void=lang==Language::cpp && declaration && at(i)=="void" && limit==end && i+1==end;
            if (limit>i && !empty_void) {
                if (!optional && !rest) ++args.minimum;
                if (args.maximum!=unlimited) ++args.maximum;
                if (rest) args.maximum=unlimited;
                if (declaration) {
                    Index name=i;
                    if (at(name)=="...") ++name;
                    if (!script() && lang!=Language::go) {
                        for (Index j=i;j<limit && at(j)!="=";j=next(j)) {
                            if (word(j)) name=j;
                            // In a function-pointer declarator the parameter name
                            // is inside the parentheses, after the asterisk.
                            if (at(j)=="(" && at(j+1)=="*" && word(j+2))
                                args.shadows.insert(at(j+2));
                        }
                    }
                    if (script()) {
                        name=parameter_name(name);
                        if (name<limit && word(name)) bind_type(args.typed,name);
                        else if (name<limit) script_bindings(name,args.shadows);
                    }
                    if (lang==Language::cpp && !c_source()) cpp_parameter(args,i,name,limit);
                    if (name<limit && word(name)) args.shadows.insert(at(name));
                }
            }
            i=limit+1;
        }
        return args;
    }

    // Detect an export only in the current declaration's short modifier list.
    void modifiers(Index start,Function& fn) const {
        if (!script()) return;
        static const Names flags{"async","default","export","abstract","public","private","protected","override","static","*"};
        while (start && flags.contains(at(start-1))) {
            --start;
            fn.is_static |= at(start)=="static";
            fn.hidden |= at(start)=="private" || at(start)=="protected";
            fn.exported |= at(start)=="export";
            fn.default_export |= at(start)=="default";
        }
    }

    // Reserve a stable local function number. The resolver never needs the body.
    void advertise(View key,Id id,const Params& args) {
        charge(key.size());
        provides.emplace(symbol(key));
        declarations.number(id);
        declarations.text(key);
        declarations.number(args.minimum);
        declarations.number(args.maximum);
    }

    // Declarations after a comma may have no initializer. Keep the scan
    // within a declaration and skip commas inside expressions and TS types.
    void additional_bindings(Index first,Index end,Names& names) const {
        for (Index i=first;i<end;) {
            auto token=at(i);
            if (token==";" || token=="}" || token==")" || token=="of" || token=="in") return;
            if (token==",") script_bindings(i+1,names);
            else if (i>first && ts[i].line>ts[i-1].line && at(i-1)!=",") return;
            auto skip=token=="<" ? generic_end(i,end,true) : i;
            i=skip>i ? skip : next(i);
        }
    }

    // Collect simple local names before resolving direct calls. An unsupported
    // callback is safer left unresolved than matched to a same-named global.
    void local_names(Function& fn) {
        std::vector<Index> declarations;
        for (Index j=fn.begin;j<fn.end;++j) {
            if (script() && !nested_ends.empty()) {
                auto nested=nested_ends.find(j);
                if (nested!=nested_ends.end()) { j=nested->second; continue; }
            }
            auto before=at(j-1);
            bool variable=script() && (before=="const" || before=="let" || before=="var");
            if (variable) additional_bindings(j,fn.end,fn.args.shadows);
            if (script() && before=="catch" && at(j)=="(") script_bindings(j+1,fn.args.shadows);
            if (!word(j)) {
                if (variable) script_bindings(j,fn.args.shadows);
                continue;
            }
            if (variable || (script() && (before=="function" || before=="class"))) {
                fn.args.shadows.insert(at(j));
                declarations.push_back(j);
                continue;
            }
            bool assigned=at(j+1)=="=" && before!="." && at(j+2)!="=";
            if (script() && assigned) fn.args.typed[at(j)].clear();
            if (assigned || (lang==Language::go && (at(j+1)==":=" || before=="var")))
                fn.args.shadows.insert(at(j));
        }
        // Resolve initializers only after all shadowing declarations are known.
        for (auto j:declarations) {
            if (at(j+1)=="=" && at(j+2)=="new" && script_shadow(fn,at(j+3))) {
                fn.args.typed[at(j)].clear();
                continue;
            }
            bind_type(fn.args.typed,j);
        }
    }

    // Values require a concrete declaration or import. Type-only imports
    // can supply an annotation but cannot stand for a constructor expression.
    String object_key(View name,bool annotation=false) const {
        if (!annotation && type_only.contains(name)) return {};
        if (auto it=imports.find(name);it!=imports.end()) return it->second;
        if (objects.contains(name)) return scope_key+String(name);
        return {};
    }

    // Namespace functions are hoisted in their own block. Skip nested
    // declarations and named function expressions during the prepass.
    void enter_namespace(Index first,Index end,const String& owner) {
        NamespaceScope scope{scope_key+owner.substr(0,owner.size()-1)+"#s:",{}};
        for (Index i=first;i<end;i=next(i)) {
            if (at(i)!="function" || at(i-1)=="=" || at(i-1)==":" || at(i-1)=="return") continue;
            Index name=i+(at(i+1)=="*" ? 2 : 1);
            if (word(name)) scope.functions.insert(at(name));
        }
        lexical.push_back(std::move(scope));
    }

    // An enclosing local value hides imported classes and namespaces even
    // when its runtime type is unknown inside a nested declaration.
    bool script_shadow(const Function& fn,View name) const {
        if (fn.args.shadows.contains(name)) return true;
        for (const auto& scope:lexical)
            if (scope.locals && (scope.locals->shadows.contains(name) || scope.functions.contains(name)))
                return true;
        return false;
    }

    // A closure captures the nearest binding, including an untyped parameter
    // that hides a typed receiver outside it. Never search past such a binding.
    const Params& receiver_scope(const Function& fn,View receiver) const {
        if (!fn.callback || fn.args.shadows.contains(receiver)) return fn.args;
        for (auto scope=lexical.rbegin();scope!=lexical.rend();++scope) {
            if (scope->functions.contains(receiver)) break;
            if (scope->locals && scope->locals->shadows.contains(receiver)) return *scope->locals;
        }
        return fn.args;
    }

    // Class statics, instance methods and constructors have separate slots.
    // Namespace functions use the same access syntax as static methods.
    String script_lookup(const Function& fn,Index j) const {
        View name=at(j);
        if (at(j-1)!="." && at(j-1)!="?.") {
            if (fn.args.shadows.contains(name) || type_only.contains(name)) return {};
            if (at(j-1)=="new") {
                if (script_shadow(fn,name)) return {};
                auto key=object_key(name);
                return key.empty() ? String{} : key+"#new";
            }
            for (auto scope=lexical.rbegin();scope!=lexical.rend();++scope) {
                if (scope->locals && scope->locals->shadows.contains(name)) return {};
                if (scope->functions.contains(name)) return scope->prefix+String(name);
            }
            auto it=imports.find(name);
            if (it!=imports.end()) return it->second;
            return scope_key+String(name);
        }
        auto index=receiver_name(ts,j-2);
        if (index==none) return {};
        View receiver=at(index);
        if (at(j-3)=="." || at(j-3)=="?.") {
            if (at(j-4)=="this" && fn.method && !fn.is_static) {
                auto field=fields.find(receiver);
                if (field==fields.end() || field->second.empty()) return {};
                return field->second+"#i:"+String(name);
            }
            if (at(j-5)=="." || at(j-5)=="?." || script_shadow(fn,at(j-4)) ||
                type_only.contains(at(j-4))) return {};
            auto ns=namespaces.find(at(j-4));
            if (ns==namespaces.end() || !word(j-2)) return {};
            return ns->second+String(receiver)+"#s:"+String(name);
        }
        if (receiver=="this" && fn.method) {
            auto base=scope_key+fn.owner.substr(0,fn.owner.size()-1);
            return base+(fn.is_static ? "#s:" : "#i:")+String(name);
        }
        const auto& types=receiver_scope(fn,receiver).typed;
        if (auto it=types.find(receiver);it!=types.end()) {
            if (it->second.empty()) return {};
            return it->second+"#i:"+String(name);
        }
        if (script_shadow(fn,receiver) || type_only.contains(receiver)) return {};
        if (auto ns=namespaces.find(receiver);ns!=namespaces.end()) {
            String key=ns->second+String(name);
            if (at(j-3)=="new") key+="#new";
            return key;
        }
        auto base=object_key(receiver);
        return base.empty() ? String{} : base+"#s:"+String(name);
    }

    // Keep class methods inside their sketch even when an examples tree
    // contains multiple unrelated applications with the same class names.
    String member_prefix() const {
        return embedded::sketch(file.path)?scope_key:"cpp:member:";
    }

    // A global qualifier after a return keyword has no left operand.
    // Bound the scan even for incomplete or machine-generated token streams.
    Index qualifier_start(Index j) const {
        static const Names before_global{"return","throw","co_return","co_await","co_yield","new","delete","case"};
        Index first=j;
        while (first>=2 && at(first-1)=="::" && word(first-2) && !before_global.contains(at(first-2))) {
            if (j-first>=128) return none;
            first-=2;
        }
        return first;
    }

    // Retain every written qualifier. Only prepend an enclosing namespace
    // when this translation unit actually introduced the nested namespace.
    String cpp_qualified(Index j) const {
        Index first=qualifier_start(j);
        if (first==none || first==j || at(first-1)=="." || at(first-1)=="->") return {};
        String path;
        for (Index i=first;i<j;i+=2) path+=String(at(i))+".";
        if (at(first-1)!="::") {
            for (auto it=cpp_scopes.rbegin();it!=cpp_scopes.rend();++it) {
                if (cpp_owners.contains(*it+String(at(first))+".")) {
                    path=*it+path;
                    break;
                }
            }
        }
        return member_prefix()+path+String(at(j));
    }

    // Constructors and destructors use the current class during construction.
    bool dynamic_this(const Function& fn) const {
        if (!hierarchy() || !fn.method || fn.owner.empty() || at(fn.name-1)=="~") return false;
        auto owner=View(fn.owner);
        owner.remove_suffix(1);
        if (owner.substr(owner.rfind('.')+1)==at(fn.name)) return false;
        for (auto i=fn.name;i && fn.name-i<32;) {
            auto token=at(--i);
            if (token=="{" || token=="}" || token==";" || token==":") break;
            if (token=="static") return false;
        }
        return true;
    }

    // Return a scoped dependency key even when the callee has not arrived yet.
    // Never search a different file globally by a bare method name.
    String lookup(const Function& fn, Index j) const {
        if (script()) return script_lookup(fn,j);
        View name=at(j);
        auto op=at(j-1);
        if (op=="." || op=="?." || op=="->" || op=="::") {
            auto receiver=at(receiver_name(ts,j-2));
            if (op=="::" && lang==Language::cpp && !c_source()) return cpp_qualified(j);
            if (at(j-3)=="." || at(j-3)=="::") return {};
            if (lang==Language::cpp && !c_source()) {
                // A qualified type is meaningful across translation units.
                // An arbitrary variable name is not evidence of a receiver type.
                if (receiver==fn.self && !receiver.empty()) return member_prefix()+fn.owner+String(name);
                return {};
            }
            if (receiver==fn.self && !receiver.empty()) return scope_key+fn.owner+String(name);
            if (fn.args.shadows.contains(receiver)) return {};
            if ((lang==Language::java || lang==Language::cpp) && word(j-2))
                return scope_key+String(receiver)+"."+String(name);
            return {};
        }
        if (fn.args.shadows.contains(name)) return {};
        // A local definition, including static, takes priority at binding time.
        if (c_source()) return "c:extern:"+String(name);
        if (lang==Language::cpp && !fn.owner.empty()) {
            if (dynamic_this(fn)) return "cpp:this:"+fn.owner+String(name);
            return (embedded::sketch(file.path)?scope_key:"cpp:bare:")+fn.owner+String(name);
        }
        if (lang==Language::go) return scope_key+String(name);
        return scope_key+fn.owner+String(name);
    }

    // Recognize simple named C++ locals at a statement boundary. Limit evidence
    // to the declaring scope and restore outer bindings when a block closes.
    struct Local {
        View name,type;
        Index end;
        bool indirect=false,pointer=false;
    };
    void observe_local(Index j,Index end,std::vector<Local>& locals) const {
        auto before=at(j-1);
        if (before!=";" && before!="{" && before!="}") return;
        if (at(j)=="const" || at(j)=="static") ++j;
        if (!word(j) || at(j)=="return" || at(j)=="throw" || at(j)=="using" || at(j)=="delete") return;
        auto type=at(j++);
        bool pointer=at(j)=="*";
        bool indirect=pointer || at(j)=="&";
        if (indirect) ++j;
        if (j>=end || !word(j)) return;
        auto after=at(j+1);
        if (after!=";" && after!="=" && after!="{") return;
        locals.push_back({at(j),type=="auto" ? View{} : type,end,indirect,pointer});
    }

    // In obj.A::f(), accept an explicit qualifier that exactly names the
    // declared receiver. A qualified call suppresses dynamic dispatch.
    String qualified_member(Index j,const std::vector<Local>& locals,const Params& args) const {
        if (j<4 || at(j-1)!="::" || !word(j-2)) return {};
        auto key=local_member(j-2,locals,args);
        if (key.empty()) return {};
        View type(key);
        type.remove_prefix(type.starts_with("cpp:poly:") ? 9 : 11);
        type.remove_suffix(at(j-2).size()+1);
        if (type.substr(type.rfind('.')+1)!=at(j-2)) return {};
        return "cpp:member:"+String(type)+"."+String(at(j));
    }

    // Keep only simple Go types in this package. A pointer and a generic
    // instantiation still have the methods of the named receiver type.
    View go_type(Index i,Index end) const {
        if (at(i)=="*") ++i;
        if (i>=end || !word(i) || at(i)=="func" || at(i)=="map" || at(i)=="chan") return {};
        auto name=at(i++);
        if (at(i)=="[") i=next(i);
        if (i==end || (i<end && (at(i)=="=" || at(i)==";" || ts[i].line>ts[i-1].line))) return name;
        return {};
    }

    // Collect a named receiver and explicitly typed parameters. A grouped
    // parameter list like a, b *Group applies its type to both names.
    void go_parameters(const Function& fn,std::vector<Local>& locals) const {
        if (!fn.self.empty()) locals.push_back({fn.self,View(fn.owner).substr(0,fn.owner.size()-1),fn.end});
        go_inputs(fn.go_params,fn.end,locals);
    }

    // A callback parameter shadows outer variables only inside its own body.
    void go_inputs(Index open,Index limit,std::vector<Local>& locals) const {
        auto end=ts[open].mate;
        Index pending=locals.size();
        for (Index i=open+1;i<end;) {
            Index stop=i;
            while (stop<end && at(stop)!=",") stop=next(stop);
            if (word(i)) locals.push_back({at(i),{},limit});
            if (stop!=i+1) {
                auto type=go_type(i+1,stop);
                while (pending<locals.size()) locals[pending++].type=type;
            }
            i=stop+1;
        }
    }

    // Only a free function declared in this file with one explicit local
    // result type supplies a receiver. A duplicate declaration cancels inference.
    void go_results() {
        for (Index i=0;i<ts.size();i=next(i)) {
            if (at(i)!="func" || !word(i+1) || at(i+2)!="(") continue;
            auto [entry,unique]=go_factories.emplace(at(i+1),Factory{});
            if (!unique) { entry->second={}; continue; }
            auto type=next(i+2);
            if (at(type)=="*") ++type;
            if (!word(type) || at(type+1)!="{") continue;
            auto args=parameters(i+2,true);
            entry->second={at(type),args.minimum,args.maximum};
        }
    }

    // Short declarations in control headers expire after their body and
    // any else branches. Count groups, so large bodies are skipped in one step.
    Index go_control_end(Index start,Index limit) const {
        size_t steps=0;
        for (Index j=start;j<limit && steps<128;j=next(j),++steps) {
            if (at(j)!="{") continue;
            if (at(next(j))!="else") return ts[j].mate;
            j=next(j);
        }
        return limit;
    }

    // Unknown short declarations still shadow an outer variable. Infer a type
    // from explicit types, allocations, literals or direct single-result calls.
    void go_local(Index i,Index end,std::vector<Local>& locals) {
        bool declared=at(i-1)=="var";
        if (!declared && at(i+1)!=":=") return;
        View type=declared ? go_type(i+1,end) : View{};
        Index j=i+2;
        if (!declared || at(i+1)=="=") {
            if (at(j)=="&") ++j;
            if (at(j)=="new" && at(j+1)=="(") {
                type=go_type(j+2,ts[j+1].mate);
                j=next(j+1);
            } else if (word(j)) {
                auto first=j++;
                if (at(j)=="[") j=next(j);
                if (at(j)=="{") { type=at(first); j=next(j); }
                else if (at(j)=="(" && first==i+2 && j==first+1) {
                    auto found=go_factories.find(at(first));
                    if (found!=go_factories.end() && !found->second.type.empty() &&
                        !shadowed(at(first),locals)) {
                        const auto& result=found->second;
                        auto count=parameters(j,false).maximum;
                        if (count>=result.minimum && count<=result.maximum) type=result.type;
                    }
                    j=next(j);
                }
            }
            if (j<end && at(j)!=";" && ts[j].line==ts[j-1].line) type={};
        }
        if (at(i-1)=="if" || at(i-1)=="for" || at(i-1)=="switch")
            end=go_control_end(j,end);
        locals.push_back({at(i),type,end});
    }

    // Only infer a receiver from a simple unchained access to a visible variable.
    String local_member(Index j,const std::vector<Local>& locals,const Params& args) const {
        if (at(j-1)!="." && at(j-1)!="->") return {};
        auto index=receiver_name(ts,j-2);
        if (!word(index) || at(index-1)=="." || at(index-1)=="->" || at(index-1)=="::") return {};
        auto receiver=at(index);
        // Keep worst-case work bounded for generated methods with many locals.
        size_t remaining=256;
        for (auto it=locals.rbegin();it!=locals.rend() && remaining; ++it,--remaining) {
            if (it->name!=receiver) continue;
            if (it->type.empty()) return {};
            if (lang==Language::go) return scope_key+String(it->type)+"."+String(at(j));
            if (hierarchy() && it->pointer!=(at(j-1)=="->")) return {};
            auto prefix=hierarchy() && it->indirect ? "cpp:poly:" : member_prefix();
            if (hierarchy() && !cpp_scopes.empty()) prefix+=cpp_scopes.back();
            return prefix+String(it->type)+"."+String(at(j));
        }
        if (lang==Language::cpp && locals.size()<=256) {
            auto param=args.typed.find(receiver);
            if (param!=args.typed.end() && args.pointers.contains(receiver)==(at(j-1)=="->")) {
                bool indirect=args.pointers.contains(receiver) || args.references.contains(receiver);
                auto prefix=hierarchy() && indirect ? "cpp:poly:" : member_prefix();
                return prefix+param->second+String(at(j));
            }
        }
        return {};
    }

    // C function pointers and Go function-valued variables can hide a
    // declared function. Do not guess when the scope is too large to inspect.
    bool shadowed(View name,const std::vector<Local>& locals) const {
        if (locals.size()>256) return true;
        for (const auto& variable:locals)
            if (variable.name==name) return true;
        return false;
    }

    // Capture only the first selector on a temporary. T(args) could also
    // call a factory, so binding must confirm a unique nominal type first.
    String temporary_member(Index j,const std::vector<Local>& locals,const Params& args) const {
        if (!config || at(j-1)!="." || (at(j-2)!=")" && at(j-2)!="}")) return {};
        auto open=ts[j-2].mate;
        if (open>=j || !word(open-1) || embedded::sketch(file.path)) return {};
        auto first=qualifier_start(open-1);
        if (first==none) return {};
        auto before=at(first-1);
        if (before=="." || before=="->" || before=="new" || before=="~") return {};
        bool absolute=before=="::";
        if (!absolute && (args.shadows.contains(at(first)) || shadowed(at(first),locals))) return {};
        String key="cpp:temp:";
        if (!absolute && !cpp_scopes.empty()) key+=cpp_scopes.back();
        for (auto i=first;i<open;i+=2) {
            if (key.size()+at(i).size()>4096) return {};
            key+=at(i);
            key+='.';
        }
        key+=at(j);
        return key;
    }

    // A grouped identifier can carry a postfix call across matching pairs.
    // In factory(leaf)(x), leaf is an argument and the result is invoked.
    Index call_open(Index name,Index end) const {
        Index first=name,open=name+1;
        // Dereferencing a function designator keeps its target in C and C++.
        // Require the full (*name) form. A product or a callback argument
        // is not a direct call to name.
        if (lang==Language::cpp && at(open)==")" && at(name-1)=="*" && at(name-2)=="(")
            --first;
        if (at(open)==")" && at(first-1)=="(") {
            while (at(open)==")" && at(first-1)=="(" && ts[open].mate==first-1) {
                --first;
                ++open;
            }
            auto previous=at(first-1);
            static const Names prefixes{"return","throw","await","yield","co_return","go","defer"};
            if ((word(first-1) && !prefixes.contains(previous)) || previous==")" ||
                previous=="]" || previous=="?." || previous=="." || previous==">") return none;
        }
        if (script() && at(open)=="?.") ++open;
        if (at(open)=="<" && type_arguments()) open=angles(open,end);
        if (lang==Language::go && at(open)=="[") open=next(open);
        return open;
    }

    // Only the lexical namespace contributes prefixes to a using directive.
    void observe_using(Index i,Index end) {
        View scope=cpp_scopes.empty() ? View{} : View(cpp_scopes.back());
        cpp_imports.observe(ts,i,end,scope);
    }

    // A declaration such as "int (*callback)(int)" introduces a local
    // function pointer. Exclude (*f)(x) in expression and return positions.
    bool pointer_declaration(Index j) const {
        if (at(j-1)!="*" || at(j-2)!="(" || at(j+1)!=")" || at(j+2)!="(") return false;
        static const Names types{"void","bool","int","long","short","double","float","char","unsigned"};
        if (!types.contains(at(j-3))) return false;
        auto after=at(next(j+2));
        return after=="=" || after==";" || after==",";
    }

    // Attribute callback expressions to the enclosing named Go function.
    // A stored closure has no known invocation and remains opaque.
    void calls(const Function& fn,Id caller) {
        static const Names keywords{"if","switch","for","while","do","catch","return","throw",
            "sizeof","alignof","decltype","new","delete","typeof","typeid","super","this",
            "synchronized","function","func","await","yield","import","export","try","with","case",
            "static_cast","dynamic_cast","reinterpret_cast","const_cast","noexcept","requires"};
        std::vector<Local> locals;
        std::vector<Index> scopes;
        bool cpp=lang==Language::cpp && !c_source();
        bool go=lang==Language::go;
        if (go) go_parameters(fn,locals);
        for (Index j=fn.begin;j<fn.end;++j) {
            if (lang==Language::cpp || go) {
                while (!locals.empty() && locals.back().end<=j) locals.pop_back();
                while (!scopes.empty() && scopes.back()<=j) scopes.pop_back();
                if (at(j)=="{") scopes.push_back(ts[j].mate);
                if (word(j)) {
                    auto end=scopes.empty() ? fn.end : scopes.back();
                    if (go) go_local(j,end,locals);
                    else if (pointer_declaration(j)) locals.push_back({at(j),{},end});
                    else if (cpp) {
                        observe_using(j,end);
                        observe_local(j,end,locals);
                    }
                }
            }
            if (script() && !nested_ends.empty()) {
                auto child=nested_ends.find(j);
                if (child!=nested_ends.end()) { j=child->second; continue; }
            }
            if ((at(j)=="=>" || at(j)=="->") && at(j+1)=="{") { j=next(j+1)-1; continue; }
            if (at(j)=="function" || at(j)=="func") {
                Index open=j+1;
                if (word(open)) ++open;
                if (at(open)=="(" && at(next(open))=="{") {
                    auto body=next(open);
                    if (go && open==j+1 && (at(next(body))=="(" || at(j-1)=="(" || at(j-1)==",")) {
                        go_inputs(open,ts[body].mate,locals);
                        j=body-1;
                    } else j=next(body)-1;
                    continue;
                }
            }
            if (!word(j) || keywords.contains(at(j)) || (!script() && at(j-1)=="new")) continue;
            // Go and JavaScript libraries can define their own assert function.
            if (at(j)=="assert" && !go && !script()) continue;
            Index open=call_open(j,fn.end);
            if (open>=fn.end || at(open)!="(") continue;
            String key=go && at(j-1)=="." ? local_member(j,locals,fn.args) : lookup(fn,j);
            if (go && at(j-1)!="." && shadowed(at(j),locals)) key.clear();
            if (cpp && (key.starts_with("cpp:this:") || at(j-1)=="*") && shadowed(at(j),locals))
                key.clear();
            if (c_source() && at(j-1)=="*" && shadowed(at(j),locals)) key.clear();
            if (cpp && key.empty()) key=local_member(j,locals,fn.args);
            if (cpp && key.empty()) key=temporary_member(j,locals,fn.args);
            if (hierarchy() && key.empty() && at(j-1)=="::") key=qualified_member(j,locals,fn.args);
            charge(key.size()+at(j).size()+24);
            bool temporary=key.starts_with("cpp:temp:");
            if (temporary) {
                auto member="cpp:member:"+key.substr(9);
                // Adding a factory can hide a class even if its methods did not change.
                dependencies.emplace(member.substr(0,member.rfind('.')));
                dependencies.emplace(std::move(member));
            } else if (!key.empty()) dependencies.emplace(symbol(key));
            // Even an anonymous caller can construct a public type from a header.
            if (temporary || (hierarchy() && (key.starts_with("cpp:bare:") ||
                    key.starts_with("cpp:this:") || key.starts_with("cpp:member:") || key.starts_with("cpp:poly:")))) {
                dependencies.emplace("cpp:hierarchy");
                dependencies.emplace("cpp:method:"+String(at(j)));
            }
            if (cpp && (key.starts_with("cpp:bare:") || key.starts_with("cpp:this:"))) {
                auto parent=key;
                parent.replace(4,4,"bare");
                dependencies.emplace(parent);
                while (outer_cpp_key(parent)) {
                    charge(parent.size());
                    dependencies.emplace(parent);
                }
            }
            if (cpp && !key.empty() && at(j-1)!="." && at(j-1)!="->" && at(j-1)!="::")
                cpp_imports.append(key,at(j),dependencies,budget);
            references.number(caller);
            references.number(ts[j].line);
            references.number(ts[j].column);
            references.text(at(j));
            references.text(key);
            references.number(parameters(open,false).maximum);
        }
    }

    // File-scope static functions never enter the linker's external namespace.
    bool internal(Index name) const {
        while (name) {
            auto part=at(--name);
            if (part=="static") return true;
            if (part==";" || part=="}" || part=="{") break;
        }
        return false;
    }

    // Return public spellings for a top-level ES symbol, accounting for
    // default exports and later named export lists. Keep aliases unique.
    std::vector<String> public_keys(View name,const Function& fn) {
        std::vector<String> keys;
        auto add=[&](View alias) {
            charge(file.path.size()+alias.size()+16);
            keys.push_back("es:export:"+module(file.path)+":"+String(alias));
        };
        if (fn.exported) add(fn.default_export ? "default" : name);
        if (auto it=exported_as.find(name);it!=exported_as.end())
            for (auto alias:it->second) add(alias);
        std::sort(keys.begin(),keys.end());
        keys.erase(std::unique(keys.begin(),keys.end()),keys.end());
        return keys;
    }

    // Share a method through public class names only. Exported namespace
    // members require both a visible namespace and an exported function.
    void declare(const Function& fn,Id id,View name) {
        if (!script() || fn.owner.empty()) {
            advertise(scope_key+fn.owner+String(name),id,fn.args);
            if (script()) for (auto& key:public_keys(name,fn)) advertise(key,id,fn.args);
            return;
        }
        String slot=(!fn.method || fn.is_static ? "#s:" : "#i:")+String(name);
        if (fn.method && name=="constructor") slot="#new";
        advertise(scope_key+fn.owner.substr(0,fn.owner.size()-1)+slot,id,fn.args);
        if (!fn.hidden && (fn.method || fn.exported))
            for (auto& owner:public_owners) advertise(owner+slot,id,fn.args);
    }

    // Recognize one complete call argument. The callback owns a half-open
    // range excluding its parameter list, the next argument and the caller.
    void script_callback(Index first,Index end,std::vector<Function>& children) {
        if (first>=end) return;
        Index start=first, last=end-1;
        while (at(start)=="(" && next(start)==end) {
            ++start;
            --end;
        }
        if (at(start)=="async" && at(start+1)!="=>") ++start;
        bool traditional=at(start)=="function";
        Index head=traditional ? start+1 : start;
        if (lang==Language::ts) head=angles(head,end,true);
        if (head>=end) return;
        bool group=at(head)=="(";
        if (!group && (traditional || !word(head))) return;
        Index separator=next(head);
        if (group && lang==Language::ts && at(separator)==":") {
            auto limit=std::min(end,separator+128);
            if (traditional) separator=body_after(separator,end);
            else {
                while (separator<limit && at(separator)!="=>") separator=next(separator);
            }
        }
        if (separator>=end || (!traditional && at(separator)!="=>")) return;
        Index body=traditional ? separator : separator+1;
        if (body>=end) return;
        if (at(body)=="{") {
            if (next(body)!=end) return;
            ++body;
            --end;
        } else if (traditional) return;
        if (lexical.size()>=80) throw Invalid{};
        charge(sizeof(Function));
        Function fn{traditional ? start : separator,body,end,{},{},{}};
        fn.callback=true;
        if (group) fn.args=parameters(head,true);
        else {
            fn.args.minimum=fn.args.maximum=1;
            fn.args.shadows.insert(at(head));
        }
        nested_ends.emplace(first,last);
        children.push_back(std::move(fn));
    }

    // An expression can continue across a line after an operator or before
    // a member access. A new identifier or block after a complete value
    // starts a statement unless the identifier is a binary or TS operator.
    bool script_statement_break(Index i) const {
        if (ts[i].line==ts[i-1].line || (!word(i) && at(i)!="{")) return false;
        static const Names operators{"in","instanceof","as","satisfies"};
        static const Names prefixes{"await","new","typeof","void","delete","yield"};
        if (operators.contains(at(i))) return false;
        // A postfix update must share a line with its operand. A prefix
        // update on its own still requires a value from the following line.
        if (at(i-1)=="++" || at(i-1)=="--") {
            if (i<2 || ts[i-2].line!=ts[i-1].line) return false;
            --i;
        }
        if (operators.contains(at(i-1)) || prefixes.contains(at(i-1))) return false;
        auto previous=at(i-1);
        return word(i-1) || ts[i-1].literal || digit(previous.front()) ||
               previous==")" || previous=="]" || previous=="}";
    }

    // A function stored or returned inside a callback is a separate scope.
    // Do not assign its calls to the enclosing callback or infer invocation.
    Index other_closure(Index i,Index end) const {
        if (at(i)=="function") {
            auto head=i+1;
            if (word(head)) ++head;
            if (at(head)!="(") return i;
            auto body=body_after(next(head),end);
            if (body>=end) return i;
            return ts[body].mate;
        }
        if (at(i)!="=>") return i;
        if (at(i+1)=="{") return ts[i+1].mate;
        Index j=i+1;
        while (j<end && at(j)!=";" && at(j)!="," && at(j)!=")" &&
               at(j)!="]" && at(j)!="}") {
            if (j>i+1 && script_statement_break(j)) break;
            j=next(j);
        }
        return j-1;
    }

    // A colon can introduce a statement after a label or switch case.
    // For nested object values, find the enclosing expression. Skip balanced
    // keys and operands, and cap the lookbehind on long or ambiguous inputs.
    bool script_object_position(Index brace) const {
        Index limit=brace>128 ? brace-128 : 0;
        while (at(brace-1)==":") {
            Index i=brace-1;
            while (i>limit) {
                auto token=at(--i);
                if (token=="?" || token==",") return true;
                if (token=="case" || token=="default" || token==";") return false;
                if (token=="{") break;
                if (ts[i].mate<i) i=ts[i].mate;
            }
            if (i<=limit) return false;
            brace=i;
        }
        static const Names operands{"=","(","[",",","?","...","!","~","&","|","^","+","-","*","/","%",
                                    "<",">","await","void","typeof","delete","in","instanceof"};
        auto before=at(brace-1);
        if (before=="return" || before=="yield") return ts[brace-1].line==ts[brace].line;
        return operands.contains(before);
    }

    // Only inspect direct entries of an object in expression position. A
    // statement block following a call on the next line is not a method body.
    void script_object_methods(Index brace) {
        if (!script_object_position(brace)) return;
        Index end=ts[brace].mate;
        for (Index entry=brace+1;entry<end;entry=next(entry)) {
            if (entry!=brace+1 && at(entry-1)!=",") continue;
            Index key=entry;
            if ((at(key)=="async" || at(key)=="get" || at(key)=="set") &&
                at(key+1)!="(" && at(key+1)!="<") ++key;
            if (at(key)=="*") ++key;
            if (key>=end) continue;
            bool computed=at(key)=="[";
            if (!computed && !word(key) && !ts[key].literal && !digit(at(key).front())) continue;
            Index open=next(key);
            if (lang==Language::ts) open=angles(open,end,true);
            if (open>=end || at(open)!="(") continue;
            auto body=body_after(next(open),end);
            if (body>=end || ts[body].mate>=end) continue;
            // Computing the key runs in the enclosing scope. Only the
            // parameter list and body introduce the method's own bindings.
            nested_ends.emplace(computed ? next(key) : entry,ts[body].mate);
            entry=body;
        }
    }

    // Discover callbacks inside nested invocations without entering a child
    // body twice. Balanced groups let us split only top-level argument commas.
    void script_callbacks(Index first,Index end,std::vector<Function>& children,bool callback=false) {
        static const Names controls{"if","for","switch","while","catch","function","return","throw","typeof"};
        for (Index i=first;i<end;++i) {
            auto child=nested_ends.find(i);
            if (child!=nested_ends.end()) { i=child->second; continue; }
            auto token=at(i);
            if (callback && token=="{") script_object_methods(i);
            // Inline JSX attributes use braces around one expression. A JSX
            // callback nested in map() still owns its own parameters and calls.
            if (token=="{" && at(i-1)=="=" && word(i-2) &&
                (file.path.ends_with(".jsx") || file.path.ends_with(".tsx"))) {
                script_callback(i+1,ts[i].mate,children);
            }
            if (token=="function" || token=="=>") {
                auto last=other_closure(i,end);
                if (callback && last>i) nested_ends.emplace(i,last);
                i=last;
                continue;
            }
            if (token!="(" || ts[i].mate>=end) continue;
            View before=at(i-1);
            if (!word(i-1) && before!=")" && before!="]" && before!="?." && before!=">") continue;
            if ((controls.contains(before) && at(i-2)!="." && at(i-2)!="?.") || at(i-2)=="function") continue;
            Index stop=ts[i].mate;
            for (Index arg=i+1;arg<stop;) {
                Index limit=arg;
                while (limit<stop && at(limit)!=",") {
                    Index skip=at(limit)=="<" ? generic_end(limit,stop,false) : limit;
                    limit=skip>limit ? skip : next(limit);
                }
                script_callback(arg,limit,children);
                arg=limit+1;
            }
        }
    }

    // Hoist direct declarations in a function body. A named expression or
    // block-scoped declaration must never escape into this lexical scope.
    std::vector<Function> script_children(const Function& fn) {
        std::vector<Function> children;
        for (Index i=fn.begin;i<fn.end;i=next(i)) {
            if (at(i)!="function") continue;
            Index start=at(i-1)=="async" ? i-1 : i;
            if (start!=fn.begin && at(start-1)!=";" && at(start-1)!="}") continue;
            Index name=i+(at(i+1)=="*" ? 2 : 1);
            if (!word(name)) continue;
            Index open=angles(name+1,fn.end);
            if (at(open)!="(") continue;
            Index body=body_after(next(open),fn.end);
            if (body>=fn.end || ts[body].mate>=fn.end) continue;
            auto owner=fn.owner+(fn.callback ? "lambda" : String(at(fn.name)))+".";
            if (owner.size()>4096 || lexical.size()>=80) throw Invalid{};
            charge(owner.size()+sizeof(Function));
            children.push_back({name,body+1,ts[body].mate,std::move(owner),{},parameters(open,true)});
            nested_ends.emplace(i,ts[body].mate);
            i=ts[body].mate;
        }
        script_callbacks(fn.begin,fn.end,children,fn.callback);
        return children;
    }

    // Signatures contain identifiers and arity only. Nested functions have
    // private slots scoped by the parent's file-local ordinal.
    void emit(Function& fn,bool property=false,bool nested=false) {
        auto& t=ts[fn.name];
        charge(fn.owner.size()+file.path.size()+t.text.size()*2+64);
        Id id=Id(facts.nodes.size());
        String name=fn.callback ? "lambda" : String(t.text);
        String display=fn.owner+name+"("+std::to_string(fn.args.minimum)+")";
        String kind=fn.method ? "method" : "function";
        if (fn.callback) kind="lambda";
        facts.nodes.push_back({file.path,t.line,t.column,name,kind,display,provider});
        // A named function expression binds its name inside the body only.
        // Suppress fallback to an outer function of the same name.
        // A callback is a caller only. Passing it never proves invocation.
        if (!fn.callback) {
            if (property) fn.args.shadows.insert(t.text);
            else if (nested) advertise(lexical.back().prefix+String(t.text),id,fn.args);
            else declare(fn,id,t.text);
        }
        if (board!=embedded::Board::none)
            bodies.push_back({id,fn.begin,fn.end,fn.owner.empty() && !fn.args.maximum});
        if (lang==Language::cpp && !c_source() && !embedded::sketch(file.path) && !anonymous_depth &&
            !fn.owner.empty() && (fn.method || !internal(fn.name))) {
            if (hierarchy() && fn.method) provides.emplace("cpp:method:"+String(t.text));
            advertise("cpp:member:"+fn.owner+String(t.text),id,fn.args);
            advertise("cpp:bare:"+fn.owner+String(t.text),id,fn.args);
        }
        if (c_source() && !internal_names.contains(t.text) && !internal(fn.name)) advertise("c:extern:"+String(t.text),id,fn.args);
        auto analyze=[&]{ local_names(fn); calls(fn,id); };
        if (script()) {
            auto children=script_children(fn);
            if (!children.empty()) {
                NamespaceScope inner{scope_key+"#local:"+std::to_string(id)+":",{},&fn.args};
                for (auto& child:children)
                    if (!child.callback) inner.functions.insert(at(child.name));
                lexical.push_back(std::move(inner));
                // A nested body also depends on the enclosing declarations.
                // Keep it out of the independent method cache.
                analyze();
                for (auto& child:children) {
                    // Arrow functions inherit lexical this. A traditional
                    // function expression has a new, unknown receiver.
                    if (fn.method && child.callback && at(child.name)=="=>") {
                        child.method=true;
                        child.is_static=fn.is_static;
                        child.owner=fn.owner;
                    }
                    Id index=Id(facts.nodes.size());
                    emit(child,false,true);
                    if (!config || !child.callback || index>=facts.nodes.size()) continue;
                    callback_owners.emplace_back(id,index);
                    if (arrows && at(child.name)=="=>") {
                        ScriptArrows::Body body{index,child.begin,child.end,std::move(child.args.shadows)};
                        arrows->by_arrow.emplace(child.name,std::move(body));
                    }
                }
                lexical.pop_back();
                return;
            }
        }
        // Call-free lambdas remain optional structure nodes. Avoid caching
        // callback references independently of enclosing lexical bindings.
        if (fn.callback) {
            size_t before=references.data.size();
            analyze();
            if (references.data.size()==before) facts.nodes.pop_back();
            return;
        }
        if (!nested && methods && fn.begin && fn.end<ts.size() && at(fn.begin-1)=="{" && at(fn.end)=="}") {
            auto range=MethodRange::span(ts[fn.begin-1],ts[fn.end]);
            methods->collect(id,range,references,dependencies,budget,analyze);
        } else analyze();
    }

    // Search a short return type, throws clause or cv-qualified tail.
    Index body_after(Index i,Index end) const {
        if (at(i)=="{") return i;
        if (script() && at(i)!=":") return none;
        if (lang==Language::java && at(i)!="throws") return none;
        Index limit=std::min(i+128,end);
        Index functionArrow=none;
        if (lang==Language::ts && at(i)==":" && at(i+1)=="(" && at(next(i+1))=="=>")
            functionArrow=next(i+1);
        for (;i<limit;i=next(i)) {
            if (at(i)=="{") {
                // A structural return type may itself contain properties,
                // methods or further object types. Jump to its paired brace.
                if (lang==Language::go && (at(i-1)=="struct" || at(i-1)=="interface")) continue;
                if (script() && (at(i-1)==":" || at(i-1)=="|" || at(i-1)=="&" ||
                                 at(i-1)=="<" || at(i-1)==",")) continue;
                return i;
            }
            // A semicolon-free macro before a namespace has no function body.
            // Leave the namespace brace and its declarations to scope().
            if (lang==Language::cpp && !c_source() && at(i)=="namespace") break;
            if (i==functionArrow) continue;
            if (at(i)==";" || at(i)=="=" || at(i)=="=>" || at(i)=="}" || at(i)=="func") break;
        }
        return none;
    }

    // A named variable initialized by an arrow has a stable caller coordinate.
    Index arrow(Index i,Index end) {
        if (!word(i+1) || at(i+2)!="=") return i;
        Index begin=i+3;
        if (at(begin)=="async") ++begin;
        begin=angles(begin,end);
        Function fn{i+1,0,0,{},{},{}};
        if (at(begin)=="(") {
            fn.args=parameters(begin,true);
            begin=next(begin);
        } else if (word(begin)) {
            fn.args.minimum=fn.args.maximum=1;
            fn.args.shadows.insert(at(begin++));
        } else return i;
        if (at(begin)==":") {
            Index limit=std::min(end,begin+128);
            while (begin<limit && at(begin)!="=>" && at(begin)!=";") begin=next(begin);
        }
        if (at(begin)!="=>" || begin+1>=end) return i;
        ++begin;
        modifiers(i,fn);
        if (at(begin)=="{") {
            fn.begin=begin+1;
            fn.end=ts[begin].mate;
            emit(fn);
            return fn.end+1;
        }
        fn.begin=fn.end=begin;
        while (fn.end<end && at(fn.end)!=";" && at(fn.end)!=",") {
            if (ts[fn.end].line!=ts[begin].line && (at(fn.end)=="export" || at(fn.end)=="const" ||
                at(fn.end)=="function" || at(fn.end)=="class")) break;
            fn.end=next(fn.end);
        }
        emit(fn);
        return fn.end;
    }

    // C, anonymous scopes and embedded sketches keep file-local lookup.
    bool hierarchy() const {
        return config && provider=="native-cpp" && !anonymous_depth && !embedded::sketch(file.path);
    }

    // Only one dependency posting per hierarchy file is needed. Every
    // constructor of a dispatch set observes the same closed declaration set.
    void hierarchy_record(const String& key,Id id,Id lo=0,Id hi=0) {
        charge(key.size()+16);
        declarations.number(id);
        declarations.text(key);
        declarations.number(lo);
        declarations.number(hi);
        provides.insert("cpp:hierarchy");
    }

    // In an elaborated type such as "struct S value {}", the second name
    // denotes an object. The base clause or class-virt-specifier disambiguates.
    Index cpp_class_name(Index first,Index body) const {
        auto name=first;
        while (name-first<8 && word(name+1) && at(name+1)!="final") {
            auto decoration=at(name);
            if (!std::all_of(decoration.begin(),decoration.end(),[](char c){
                return (c>='A' && c<='Z') || digit(c) || c=='_';
            })) return first;
            ++name;
        }
        return name+1<body && (at(name+1)==":" || at(name+1)=="final") ? name : first;
    }

    // File-local macro definitions and undefinitions override indexed evidence.
    MacroForm local_macro(Index use) const {
        auto it=std::lower_bound(local_macros.begin(),local_macros.end(),use,
            [](const auto& item,Index index){return item.first<index;});
        return it!=local_macros.end() && it->first==use ? it->second : MacroForm::unknown;
    }

    struct Base {
        Index name=none;
        String qualified,wrapper;
    };

    // Extract one nominal base without changing the original token coordinates.
    // A wrapper may expose the entire base specifier, or only its type name.
    Base cpp_base(Index first,Index end) const {
        auto skip_access=[&](Index i) {
            while (i<end && (at(i)=="public" || at(i)=="protected" ||
                             at(i)=="private" || at(i)=="virtual")) ++i;
            return i;
        };
        auto i=skip_access(first);
        Base base;
        if (word(i) && at(i+1)=="(") {
            auto shape=local_macro(i);
            if (next(i+1)!=end || shape==MacroForm::opaque) return {};
            if (shape==MacroForm::identity) base.wrapper='=';
            base.wrapper+=at(i);
            --end;
            i=skip_access(i+2);
        }
        bool absolute=at(i)=="::";
        if (absolute) ++i;
        while (i<end && word(i)) {
            base.name=i;
            if (base.qualified.size()+at(i).size()>4096) return {};
            base.qualified+=String(at(i++))+".";
            if (i>=end || at(i)!="::") break;
            ++i;
            if (i==end) return {};
        }
        if (base.name==none || i!=end) return {};
        if (!absolute && base.qualified.find('.')==base.qualified.size()-1)
            base.qualified.insert(0,1,'?');
        return base;
    }

    // Emit one class and defer validation of indexed base wrappers to binding.
    void cpp_class(Index i,Index name,Index body,const String& owner) {
        if (at(i-1)=="enum" || (at(i)!="class" && at(i)!="struct")) return;
        auto k=name+1;
        bool final=at(k)=="final";
        if (final) ++k;
        Base base;
        if (at(k)==":") {
            base=cpp_base(k+1,body);
            if (base.name==none) return;
            cpp_derived.insert(owner);
            k=body;
        }
        if (k!=body) return;
        const auto& token=ts[name];
        Id id=Id(facts.nodes.size());
        charge(file.path.size()+token.text.size()+owner.size()+96);
        facts.nodes.push_back({file.path,token.line,token.column,String(token.text),String(at(i)),
                               owner.substr(0,owner.size()-1),provider});
        auto key="cpp:type:"+String(final?"2":"0")+owner+"|"+base.qualified;
        if (!base.wrapper.empty()) key+="|"+base.wrapper;
        auto line=base.name==none ? 0 : ts[base.name].line;
        hierarchy_record(key,id,line,line);
        if (base.name==none) return;
        dependencies.insert("cpp:hierarchy");
        references.number(id);
        references.number(ts[base.name].line);
        references.number(ts[base.name].column);
        references.text(at(base.name));
        references.text("cpp:parent:"+owner);
        references.number(0);
    }

    // Normalize simple parameter types while discarding local parameter
    // names. Unknown declarators disable dispatch, not lexical lookup.
    String cpp_shape(Index open) const {
        auto end=ts[open].mate;
        String shape="(";
        static const Names modifiers{"const","volatile","signed","unsigned","short","long","struct","class"};
        if (end-open>128) return {};
        for (Index start=open+1;start<end;) {
            Index last=start;
            while (last<end && at(last)!="," && at(last)!="=") {
                if (at(last)=="<") {
                    auto after=angles(last,end);
                    if (after==last) return {};
                    last=after;
                } else ++last;
            }
            auto stop=last;
            bool named=false;
            for (auto k=start;k+1<last;++k)
                if (word(k) && !modifiers.contains(at(k))) named=true;
            if (named && word(last-1) && at(last-2)!="::" && !modifiers.contains(at(last-1))) --stop;
            for (auto k=start;k<stop;++k) {
                auto s=at(k);
                if (!word(k) && s!="::" && s!="*" && s!="&" && s!="<" && s!=">" && s!=",")
                    return {};
                if (shape.size()+s.size()>2048) return {};
                shape+=s;
                shape+=' ';
            }
            shape+=',';
            while (last<end && at(last)!=",") last=next(last);
            start=last+1;
        }
        shape+=')';
        for (Index i=end+1;at(i)=="const" || at(i)=="volatile" || at(i)=="&";++i)
            shape+=at(i);
        return shape;
    }

    // Method prototypes are retained for abstract interfaces. A separately
    // indexed out-of-line body has priority over a prototype at bind time.
    void cpp_slot(const Function& fn,Index open,Index end,bool prototype) {
        if (!hierarchy() || fn.owner.empty() || at(fn.name-1)=="~") return;
        bool virt=false,final=false,override=false;
        for (Index j=fn.name;j && fn.name-j<24;) {
            auto s=at(--j);
            if (s=="{" || s=="}" || s==";" || s==":") break;
            if (s=="static") return;
            if (s=="virtual") virt=true;
        }
        Index tail=next(open);
        for (;tail<end && tail-next(open)<32;++tail) {
            auto s=at(tail);
            if (s=="override") override=true;
            else if (s=="final") final=true;
            else if (s!="const" && s!="volatile" && s!="&" && s!="noexcept") break;
        }
        if (!virt && !override && !final && !cpp_derived.contains(fn.owner)) return;
        auto& t=ts[fn.name];
        Id id=Id(facts.nodes.size());
        Id lo=fn.args.minimum,hi=fn.args.maximum;
        if (prototype) {
            if (!virt && !override && !final) return;
            if (at(tail)=="=" && at(tail+1)=="0") tail+=2;
            if (at(tail)!=";") return;
            auto args=parameters(open,true);
            lo=args.minimum;
            hi=args.maximum;
            auto signature=fn.owner+String(t.text)+"("+std::to_string(lo)+")";
            charge(signature.size()+t.text.size()+file.path.size()+96);
            facts.nodes.push_back({file.path,t.line,t.column,String(t.text),"method",signature,provider});
        }
        auto flags=char('0'+int(virt)+2*int(final)+4*int(prototype));
        hierarchy_record("cpp:slot:"+String(1,flags)+fn.owner+String(t.text)+"|"+cpp_shape(open),
                         id,lo,hi);
    }

    // LIB_API(T) name(args) can wrap a return type. Require a complete
    // definition so attributes or a trailing noexcept(expr) stay on the owner.
    bool return_macro(Index name,Index open,Index end) const {
        Index actual=next(open);
        if (actual!=open+3 || !word(open+1) || !word(actual) || at(actual+1)!="(" ||
            next(actual+1)>=end || at(next(actual+1))!="{") return false;
        if (word(name-1) && at(name-1)!="static" && at(name-1)!="inline" && at(name-1)!="extern")
            return false;
        if (at(name).find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ_0123456789")!=View::npos)
            return false;
        static const Names attributes{"noexcept","throw","requires","__attribute__","__declspec"};
        return !attributes.contains(at(actual));
    }

    // A delegating initializer names the class itself and is the only entry
    // before the body. Leave ordinary fields and base initializers untouched.
    Index delegation(const Function& fn,Index tail,Index end) const {
        if (lang!=Language::cpp || !fn.method || at(tail)!=":" || at(tail+1)!=at(fn.name))
            return none;
        auto name=at(fn.name);
        auto owner=View(fn.owner);
        if (owner.empty()) return none;
        owner.remove_suffix(1);
        if (owner.substr(owner.rfind('.')+1)!=name || at(fn.name-1)=="~") return none;
        Index args=tail+2;
        if (at(args)!="(" && at(args)!="{") return none;
        auto body=next(args);
        return body<end && at(body)=="{" ? args : none;
    }

    // Record the constructor site independently of cached body references.
    void delegate_call(const Function& fn,Index args,Id caller) {
        auto& name=ts[args-1];
        auto key=member_prefix()+fn.owner+String(name.text);
        charge(key.size()+name.text.size()+24);
        dependencies.emplace(key);
        references.number(caller);
        references.number(name.line);
        references.number(name.column);
        references.text(name.text);
        references.text(key);
        references.number(parameters(args,false).maximum);
    }

    // Go receiver methods are keyed by declaring type. Unqualified Go calls
    // still look up package functions, never arbitrary receiver methods.
    Index routine(Index i,Index end,const String& owner,bool member,bool property=false) {
        Index name=i;
        Function fn{i,0,0,owner,{},{}};
        fn.method=member;
        if (member) {
            fn.self="this";
            if (script()) modifiers(i,fn);
        }
        if (lang==Language::go) {
            if (at(i)!="func") return i;
            name=i+1;
            if (at(name)=="(") {
                Index finish=ts[name].mate;
                if (name+1>=finish) return i;
                Index type=name+1;
                if (word(type) && (word(type+1) || at(type+1)=="*")) {
                    fn.self=at(type);
                    ++type;
                }
                if (at(type)=="*") ++type;
                if (!word(type)) return i;
                Index tail=type+1;
                if (at(tail)=="[") tail=next(tail);
                if (tail!=finish) return i;
                fn.owner=String(at(type))+".";
                fn.method=true;
                name=finish+1;
            }
        } else if (script() && !member) {
            if (at(i)!="function") return i;
            name=i+1;
            if (at(name)=="*") ++name;
            modifiers(i,fn);
        } else {
            if (at(i-1)=="@" || at(i-1)=="." || at(i-1)=="=") return i;
            if (lang==Language::cpp && at(i-1)=="::" && word(i-2)) {
                auto first=qualifier_start(i);
                if (first==none) return i;
                for (Index k=first;k<i;k+=2) fn.owner+=String(at(k))+".";
                fn.method=true;
                fn.self="this";
            }
        }
        if (!word(name)) return i;
        static const Names non_functions{"if","else","for","while","switch","return","sizeof",
                                         "__attribute__","__declspec","alignof","typeof","do"};
        if (lang==Language::cpp && non_functions.contains(at(name))) return i;
        fn.name=name;
        Index open=angles(name+1,end,lang==Language::ts);
        if (lang==Language::go && at(open)=="[") open=next(open);
        if (at(open)!="(") return i;
        if (lang==Language::cpp && return_macro(name,open,end)) return i;
        if (lang==Language::go) fn.go_params=open;
        if (c_source() && at(next(open))==";" && internal(name)) internal_names.insert(at(name));
        auto initializer=delegation(fn,next(open),end);
        Index body=initializer==none ? body_after(next(open),end) : next(initializer);
        if (body==none || body>=end) {
            if (member && lang==Language::cpp) cpp_slot(fn,open,end,true);
            return i;
        }
        fn.begin=body+1;
        fn.end=ts[body].mate;
        fn.args=parameters(open,true);
        if (member && lang==Language::cpp) cpp_slot(fn,open,body,false);
        if (initializer!=none) delegate_call(fn,initializer,Id(facts.nodes.size()));
        emit(fn,property);
        return fn.end+1;
    }

    // Inspect direct object entries only. Skip computed keys, parameter lists
    // and bodies as units so nested code cannot become a file-level routine.
    void script_properties(Index brace,const String& owner) {
        Index end=ts[brace].mate;
        if (end==none) return;
        for (Index key=brace+1;key<end;key=next(key)) {
            if (key!=brace+1 && at(key-1)!=",") continue;
            Index colon=next(key);
            if (at(colon)!=":") continue;
            Index value=colon+(at(colon+1)=="async" ? 2 : 1);
            if (at(value)=="function") routine(value,end,owner,false,true);
        }
    }

    // An unnamed namespace injects declarations into the enclosing lookup
    // scope, but its functions and methods must never be exported to other files.
    Index cpp_namespace(Index i,Index end,const String& owner,unsigned depth,Index visibleUntil) {
        Index j=i+1;
        if (at(j)=="{") {
            ++anonymous_depth;
            scope(j+1,ts[j].mate,owner,false,depth+1,visibleUntil);
            --anonymous_depth;
            return next(j);
        }
        auto name=owner;
        auto prior=cpp_scopes.size();
        while (j<end && word(j)) {
            name+=String(at(j++))+".";
            if (name.size()>4096 || cpp_scopes.size()>=80) throw Invalid{};
            cpp_scopes.push_back(name);
            if (at(j)!="::") break;
            ++j;
            if (at(j)=="inline") ++j;
        }
        if (j>=end || at(j)!="{") {
            cpp_scopes.resize(prior);
            return i;
        }
        for (auto k=prior;k<cpp_scopes.size();++k) {
            charge(cpp_scopes[k].size());
            cpp_owners.insert(cpp_scopes[k]);
        }
        scope(j+1,ts[j].mate,name,false,depth+1);
        cpp_scopes.resize(prior);
        return next(j);
    }

    // Recurse only into declarations. Parenthesized parameters, call bodies and
    // ordinary statement blocks must not become new top-level functions.
    void scope(Index i,Index end,const String& owner,bool member,unsigned depth,Index visibleUntil=none) {
        static const Names types{"class","interface","struct","record","enum","namespace"};
        if (depth>80 || owner.size()>4096) throw Invalid{};
        if (visibleUntil==none) visibleUntil=end;
        bool cpp=lang==Language::cpp && !c_source();
        while (i<end) {
            // A template parameter such as "class T" is not a class body.
            // Resume at the declaration immediately after the parameter list.
            if (cpp && at(i)=="template" && at(i+1)=="<") {
                auto after=angles(i+1,end);
                if (after>i+1) { i=after; continue; }
            }
            if (cpp && at(i)=="using") observe_using(i,visibleUntil);
            if (cpp && at(i)=="namespace") {
                auto after=cpp_namespace(i,end,owner,depth,visibleUntil);
                if (after>i) { i=after; continue; }
            }
            // In C, "struct T *f(...)" is a return type. Its brace starts f.
            if (!c_source() && lang!=Language::go && types.contains(at(i)) && word(i+1)) {
                Index j=i+2;
                while (j<end && j-i<128 && at(j)!="{" && at(j)!=";" && at(j)!="=") {
                    auto after=lang==Language::ts ? angles(j,end,true) : j;
                    j=after>j ? after : next(j);
                }
                if (j<end && at(j)=="{") {
                    auto declaration=cpp && (at(i)=="class" || at(i)=="struct") ? cpp_class_name(i+1,j) : i+1;
                    String name=owner+String(at(declaration))+".";
                    if (lang==Language::cpp) {
                        charge(name.size());
                        cpp_owners.insert(name);
                        if (hierarchy()) cpp_class(i,declaration,j,name);
                    }
                    auto outer=std::move(public_owners);
                    auto saved_fields=std::move(fields);
                    fields.clear();
                    if (script() && at(i)=="class") field_types(j+1,ts[j].mate);
                    public_owners.clear();
                    if (script() && !depth) {
                        Function type{i+1,0,0,{},{},{}};
                        modifiers(i,type);
                        public_owners=public_keys(at(i+1),type);
                    }
                    bool lexical_scope=lang==Language::ts && at(i)=="namespace";
                    if (lexical_scope) enter_namespace(j+1,ts[j].mate,name);
                    scope(j+1,ts[j].mate,name,at(i)!="namespace",depth+1);
                    if (lexical_scope) lexical.pop_back();
                    public_owners=std::move(outer);
                    fields=std::move(saved_fields);
                    i=next(j);
                    continue;
                }
            }
            if (script() && at(i)=="{" && at(i-1)=="=") script_properties(i,owner);
            if (script() && at(i)=="(") {
                std::vector<Function> callbacks;
                script_callbacks(i,next(i),callbacks);
                for (auto& callback:callbacks) emit(callback);
            }
            Index after=i;
            if (word(i)) {
                if (script() && !member && (at(i)=="const" || at(i)=="let" || at(i)=="var"))
                    after=arrow(i,end);
                else after=routine(i,end,owner,member);
            }
            i=after>i ? after : next(i);
        }
    }
public:
    // Replace identifiers by their spelling while retaining the original sites.
    explicit Scanner(const File& input,const Project* project=nullptr,const std::vector<Alias>& aliases={},Methods* cache=nullptr,
                     ScriptArrows* ranges=nullptr):
        file(input),lang(language(input.path)),provider(extra_provider(input.path)),
        ts(tokenize(input.text,lang,cache)),config(project),methods(cache),arrows(lang==Language::ts ? ranges : nullptr) {
        if (aliases.empty()) return;
        size_t i=0;
        for (Index j=0;j<ts.size();++j) {
            auto& token=ts[j];
            while (i<aliases.size() && std::tie(aliases[i].line,aliases[i].column)<std::tie(token.line,token.column)) ++i;
            if (i==aliases.size()) break;
            const auto& alias=aliases[i];
            if (alias.line!=token.line || alias.column!=token.column) continue;
            if (!alias.name.empty()) token.text=alias.name;
            if (alias.macro!=MacroForm::unknown) local_macros.emplace_back(j,alias.macro);
        }
    }

    // Standalone semantic graphs still need to reach the enclosing function
    // from a callback. The optional outline supplies more precise parents.
    void link_callbacks(Facts& output) const {
        if (callback_owners.empty()) return;
        embedded::Evidence links(file,output);
        for (auto [parent,id]:callback_owners) {
            const auto& node=output.nodes[id];
            links.link(parent,id,{node.line,node.column},node.name,"contains");
        }
        links.finish();
    }

    // Sort dependency keys to make updates independent of hash iteration order.
    Facts run(embedded::Board target=embedded::Board::none,const std::vector<MacroSignature>& macros={}) {
        board=target;
        for (const auto& macro:macros) {
            charge(macro.name.size()+32);
            declarations.number(unlimited);
            declarations.text("cpp:macro:"+macro.name);
            declarations.text(macro.form==MacroForm::identity ? "identity" : "opaque");
        }
        if (!macros.empty()) provides.insert("cpp:hierarchy");
        context();
        if (lang==Language::go) go_results();
        scope(0,ts.size(),{},false,0);
        facts.modules=std::move(modules.data);
        facts.declarations=std::move(declarations.data);
        facts.references=std::move(references.data);
        facts.provides.assign(provides.begin(),provides.end());
        facts.requires_keys.assign(dependencies.begin(),dependencies.end());
        if (board!=embedded::Board::none) embedded::firmware(file,facts,board,ts,bodies);
        std::sort(facts.provides.begin(),facts.provides.end());
        std::sort(facts.requires_keys.begin(),facts.requires_keys.end());
        return std::move(facts);
    }
};

struct Match { Id id,minimum,maximum,next; };

class Binder final : public Resolver {
    proofs::Index lean;
    // Store one ordinal per spelling and append overloads to a shared table.
    // Most names have one candidate and need no separate vector allocation.
    std::unordered_map<String,Id> index;
    std::vector<Match> candidates;
    std::unordered_set<Id> protocols;
    std::unordered_set<Id> rattle_constructors;
    std::unordered_map<String,String> forwarders;
    CppHierarchy hierarchy;
    science::Index publications;
    struct GoVariant { Id count; String path; };
    std::map<Id,GoVariant> go_variants;

    // Stop at the first declared scope, even if its overloads do not fit.
    // Unnamed namespaces and static helpers are visible only in this file.
    String cpp_target(View path,View spelling,View name) const {
        String prefix="native-cpp:"+String(path)+":";
        bool bare=spelling.starts_with("cpp:bare:");
        size_t start=bare ? 9 : 11;
        String key(spelling);
        do {
            String local=prefix+key.substr(start);
            if (index.contains(local)) return local;
            if (!bare || index.contains(key)) return key;
        } while (outer_cpp_key(key));
        return prefix+String(name);
    }

    // Lookup uses the same file-local guards as an explicit qualified call.
    // Never choose a winner between imports by source or hash-table order.
    String imported_cpp(View path,View encoded,Site& site) const {
        Reader groups{encoded};
        auto direct=groups.text();
        String implicit;
        if (direct.starts_with("cpp:this:")) {
            implicit="cpp:bare:"+String(direct.substr(9));
            direct=implicit;
        }
        String local=direct.starts_with("cpp:bare:") ? cpp_target(path,direct,site.name) : String(direct);
        if (index.contains(local)) return local;
        String match;
        while (!groups.empty()) {
            bool found=false;
            for (;;) {
                auto spelling=groups.text();
                if (spelling.empty()) break;
                if (!spelling.starts_with("cpp:member:")) throw std::runtime_error("invalid C++ import");
                if (found) continue;
                auto key=cpp_target(path,spelling,site.name);
                if (!index.contains(key)) continue;
                if (!match.empty() && key!=match) {
                    site.reason="ambiguous";
                    return {};
                }
                found=true;
                match=std::move(key);
            }
        }
        return match;
    }

    // A re-export can rename a function or the receiver of a method.
    // Preserve the exact member through an owner rename. Cycles, collisions
    // and excessive chains never choose a candidate by insertion order.
    String rattle_target(View key,Site& site) const {
        constexpr View route="rattle:route:",function="rattle:fn:",type="uses:rattle:type:";
        bool call=key.starts_with(function);
        View name=key.substr(call?function.size():type.size());
        String item(route);
        View member;
        if (call) {
            auto split=name.rfind("::");
            if (split==View::npos) return {};
            auto owner=name.substr(0,split);
            if (!owner.empty()) item.append(owner).push_back('/');
            item.append(name.substr(split+2));
            if (!forwarders.contains(item)) {
                item.assign(route).append(owner);
                member=name.substr(split);
            }
        } else item.append(name);

        for (unsigned depth=0;;++depth) {
            auto hit=forwarders.find(item);
            if (hit==forwarders.end()) {
                if (!depth) return {};
                break;
            }
            if (hit->second.empty() || depth>=12) {
                site.reason="ambiguous";
                return {};
            }
            item=hit->second;
        }
        View destination=View(item).substr(route.size());
        if (!call) return String(type)+String(destination);
        if (!member.empty()) return String(function)+String(destination)+String(member);
        auto slash=destination.rfind('/');
        View owner=slash==View::npos?View{}:destination.substr(0,slash);
        return String(function)+String(owner)+"::"+String(destination.substr(slash+1));
    }

    // Do not break ties by declaration order. Overly broad buckets stay unknown.
    Id target(View key,Id arity,Site& site) const {
        if (key.empty()) return unlimited;
        if (key.starts_with("lisp:imports:")) {
            // Multiple import paths are possible. A spelling exported by two
            // distinct modules is ambiguous even if just one arity fits.
            Reader keys{key.substr(sizeof("lisp:imports:")-1)};
            View match;
            while (!keys.empty()) {
                auto candidate=keys.text();
                if (!candidate.starts_with("lisp:export:")) throw std::runtime_error("invalid Lisp import");
                if (!index.contains(String(candidate))) continue;
                if (!match.empty() && match!=candidate) { site.reason="ambiguous"; return unlimited; }
                match=candidate;
            }
            if (match.empty()) return unlimited;
            key=match;
        }
        if (key.starts_with("shell:include:")) {
            // Even one matching function is unsafe if two scripts have this basename.
            auto source=forwarders.find(String(key.substr(0,key.rfind(':')+1)));
            if (source==forwarders.end()) return unlimited;
            if (source->second.empty()) { site.reason="ambiguous"; return unlimited; }
        }
        auto it=index.find(String(key));
        if (it==index.end() && !forwarders.empty() &&
            (key.starts_with("rattle:fn:") || key.starts_with("uses:rattle:type:"))) {
            auto remote=rattle_target(key,site);
            if (!remote.empty()) it=index.find(remote);
        }
        if (it==index.end() && key.starts_with("es:export:")) {
            // Keep the member suffix intact through aliases. A bounded walk
            // also terminates cycles of otherwise valid re-export declarations.
            auto base=symbol(key);
            String suffix(key.substr(base.size()));
            String name(base);
            for (int depth=0;depth<12;++depth) {
                auto alias=forwarders.find(name);
                if (alias==forwarders.end()) break;
                if (alias->second.empty()) { site.reason="ambiguous"; return unlimited; }
                name=alias->second;
                it=index.find(name+suffix);
                if (it!=index.end()) break;
            }
        }
        if (it==index.end()) return unlimited;
        Id found=unlimited;
        const bool lisp=key.starts_with("lisp:") || key.starts_with("infer:lisp:");
        const Id first=candidates[it->second].id;
        size_t remaining=64;
        for (Id position=it->second;position!=unlimited;position=candidates[position].next) {
            if (!remaining--) { site.reason="ambiguous"; return unlimited; }
            auto candidate=candidates[position];
            // Lisp alternatives on the same declaration may overlap. Distinct
            // declarations cannot be disambiguated by counting arguments.
            if (lisp && candidate.id!=first) { site.reason="ambiguous"; return unlimited; }
            if (arity<candidate.minimum || arity>candidate.maximum) continue;
            if (found!=unlimited && !lisp) { site.reason="ambiguous"; return unlimited; }
            found=candidate.id;
        }
        return found;
    }

    // GOOS file suffixes are implicit build constraints. Fold the documented
    // port aliases so that their overlapping suffixes never justify a choice.
    static View go_file_os(View file) {
        static const Names systems{"aix","android","darwin","dragonfly","freebsd","illumos","ios",
            "js","linux","netbsd","openbsd","plan9","solaris","wasip1","windows"};
        static const Names architectures{"386","amd64","arm","arm64","loong64","mips","mipsle",
            "mips64","mips64le","ppc64","ppc64le","riscv64","s390x","wasm"};
        if (!file.ends_with(".go")) return {};
        file.remove_suffix(3);
        file.remove_prefix(file.rfind('/')+1);
        if (file.ends_with("_test")) file.remove_suffix(5);
        auto split=file.rfind('_');
        if (split==View::npos || !split) return {};
        auto os=file.substr(split+1);
        if (architectures.contains(os)) {
            file=file.substr(0,split);
            split=file.rfind('_');
            if (split==View::npos || !split) return {};
            os=file.substr(split+1);
        }
        if (os=="android") return "linux";
        if (os=="ios") return "darwin";
        if (os=="illumos") return "solaris";
        return systems.contains(os) ? os : View{};
    }

    // A local Go definition can only win if all other matching declarations
    // belong to mutually exclusive OS files. Ordinary duplicate definitions,
    // aliases, shared files and user-defined build tags still abstain.
    Id go_platform_target(View path,View key,Id arity) const {
        auto os=go_file_os(path);
        if (os.empty()) return unlimited;
        auto entry=index.find(String(key));
        if (entry==index.end()) return unlimited;
        Id found=unlimited;
        size_t budget=64;
        for (Id position=entry->second;position!=unlimited;position=candidates[position].next) {
            if (!budget--) return unlimited;
            auto candidate=candidates[position];
            if (arity<candidate.minimum || arity>candidate.maximum) continue;
            auto owner=go_variants.upper_bound(candidate.id);
            if (owner==go_variants.begin()) return unlimited;
            --owner;
            if (candidate.id-owner->first>=owner->second.count) return unlimited;
            const auto& file=owner->second.path;
            if (file==path) {
                if (found!=unlimited) return unlimited;
                found=candidate.id;
            } else {
                auto other=go_file_os(file);
                if (other.empty() || other==os) return unlimited;
            }
        }
        return found;
    }

    // A local declaration shadows imports. Otherwise every explicitly
    // imported file competes on equal terms, regardless of stream order.
    void bind_document(View data,Id caller,Site site,Graph& graph) const {
        Reader record{data};
        auto relation=record.text();
        bool optional=relation.ends_with('?');
        if (optional) relation.remove_suffix(1);
        if (relation!="uses" && relation!="calls" && relation!="links" && relation!="includes" &&
            relation!="sends" && relation!="receives" && relation!="instantiates")
            throw std::runtime_error("invalid document relation");
        auto key=record.text();
        if (!record.empty() && !index.contains(String(key))) {
            key={};
            while (!record.empty()) {
                auto candidate=record.text();
                if (!index.contains(String(candidate))) continue;
                if (!key.empty() && key!=candidate) {
                    site.reason="ambiguous";
                    key={};
                    break;
                }
                key=candidate;
            }
        }
        auto id=target(key,0,site);
        if (id!=unlimited) {
            site.reason=relation=="calls"?"lexical-candidate":relation;
            graph.edges.push_back({caller,id,std::move(site)});
        } else if (!optional || site.reason=="ambiguous") {
            graph.nodes[caller].unresolved.push_back(std::move(site));
        }
    }

public:
    // Own keys after the file's cache buffer is released.
    void add(View path,Id base,const Facts& file) override {
        if (extra_provider(path)=="native-cpp") hierarchy.file(path,file.modules);
        if (!file.nodes.empty() && !go_file_os(path).empty())
            go_variants.emplace(base,GoVariant{Id(file.nodes.size()),String(path)});
        Id module=path.ends_with(".lean") && !file.nodes.empty()?lean.file(path):unlimited;
        Reader input{file.declarations};
        while (!input.empty()) {
            Id id=input.number();
            String key(input.text());
            if (id==unlimited) {
                auto remote=input.text();
                if (key.starts_with("cpp:macro:")) {
                    hierarchy.macro(path,View(key).substr(10),remote);
                    continue;
                }
                bool script=key.starts_with("shell:include:") && remote=="shell:library";
                bool alias=key.starts_with("es:export:") && remote.starts_with("es:export:");
                bool rattle=key.starts_with("rattle:route:") && remote.starts_with("rattle:route:");
                if (!alias && !script && !rattle) throw std::runtime_error("invalid export alias");
                auto [it,added]=forwarders.emplace(key,remote);
                if (!added) it->second.clear();
                continue;
            }
            Id lo=input.number(),hi=input.number();
            if (id>=file.nodes.size() || id>=unlimited-base || lo>hi || key.empty())
                throw std::runtime_error("invalid function fact");
            if (key.starts_with("science:")) {
                publications.add(path,View(key).substr(8),base+id);
                continue;
            }
            if (module!=unlimited && key.starts_with("lean:")) {
                lean.add(module,base+id,key,file.nodes[id].name,lo);
                continue;
            }
            if (hierarchy.add(path,key,base+id,lo,hi)) continue;
            if (candidates.size()>=unlimited) throw std::length_error("too many overloads");
            if (key.starts_with("swift:base:") && file.nodes[id].kind=="protocol")
                protocols.insert(base+id);
            // Tuple structs and variants share call syntax with functions.
            // A pattern may destructure them without executing any call.
            if (key.starts_with("rattle:fn:") &&
                (file.nodes[id].kind=="rattle-variant" || file.nodes[id].kind=="struct"))
                rattle_constructors.insert(base+id);
            auto head=index.try_emplace(std::move(key),unlimited).first;
            candidates.push_back({base+id,lo,hi,head->second});
            head->second=Id(candidates.size()-1);
        }
    }

    // Preserve local callers and global target IDs across arbitrary file order.
    void bind(View path,Id base,const Facts& file,Graph& graph) const override {
        science::Visibility document;
        proofs::Lookup lookup(lean,base);
        Reader input{file.references};
        while (!input.empty()) {
            Id caller=input.number();
            Site site{input.number(),input.number(),String(input.text()),"unresolved"};
            auto key=input.text();
            auto arity=input.number();
            String local;
            // A bare name in a member body can refer to a file helper. Never
            // fall through a conflicting overload or an explicit qualification.
            if (key.starts_with("cpp:parent:")) {
                auto parent=hierarchy.parent(String(key.substr(11)));
                if (parent!=unlimited) {
                    site.reason="inherits";
                    graph.edges.push_back({caller,parent,std::move(site)});
                }
                continue;
            }
            // Imported names may shadow the implicit object. Preserve the lexical
            // import resolution path without deriving virtual receiver candidates.
            if (key.starts_with("cpp:") && hierarchy.bind(path,key,arity,caller,site,graph,
                [&](const String& name){ return index.contains(name); },
                [&](const String& name,Site& position){ return target(name,arity,position); })) continue;
            if (key.starts_with("cpp:poly:")) {
                local="cpp:member:"+String(key.substr(9));
                key=local;
            }
            String bare;
            if (key.starts_with("cpp:this:")) {
                bare="cpp:bare:"+String(key.substr(9));
                key=bare;
            }
            if (key.starts_with("cpp:using:")) {
                local=imported_cpp(path,key.substr(sizeof("cpp:using:")-1),site);
                key=local;
            } else if (key.starts_with("cpp:member:") || key.starts_with("cpp:bare:")) {
                local=cpp_target(path,key,site.name);
                // Only a missing unqualified name may fall back to a header.
                // A closer declaration still shadows it at the wrong arity.
                if (!file.modules.empty() && key.starts_with("cpp:bare:") && !index.contains(local))
                    site.reason="header-pending";
                key=local;
            } else if (key.starts_with("c:extern:")) {
                local="native-c:"+String(path)+":"+site.name;
                if (index.contains(local)) key=local;
            }
            // Sketch interrupt handlers use the normal cross-tab lookup,
            // but registration is a separate relation from invocation.
            bool callback=key.starts_with("callback:sketch:");
            if (callback) key.remove_prefix(sizeof("callback:")-1);
            if (caller>=graph.nodes.size()) throw std::runtime_error("invalid call fact");
            if (key.starts_with("science:")) {
                publications.bind(document,path,key.substr(8),caller,std::move(site),graph);
                continue;
            }
            if (key.starts_with("lean:")) {
                lookup.bind(path,key,caller,std::move(site),arity,graph);
                continue;
            }
            if (key.starts_with("doc:")) {
                bind_document(key.substr(4),caller,std::move(site),graph);
                continue;
            }
            // An AnTT library import needs both a public declaration and
            // an accessible path. Keep inaccessible sites visible as misses.
            if (key.starts_with("antt:guard:")) {
                Reader guards{key.substr(sizeof("antt:guard:")-1)};
                key=guards.text();
                while (!guards.empty()) {
                    if (index.contains(String(guards.text()))) key={};
                }
            }
            Id id=target(key,arity,site);
            if (id==unlimited && site.reason=="ambiguous" && key.starts_with("native-go:"))
                id=go_platform_target(path,key,arity);
            // An absent or ambiguous hardware label is not an unresolved call.
            if (key.starts_with("net:") && id==unlimited) continue;
            if (id==unlimited) graph.nodes[caller].unresolved.push_back(std::move(site));
            else {
                if (callback) site.reason="registers";
                else if (key.starts_with("net:")) site.reason="matches_net";
                else if (key.starts_with("instantiates:")) site.reason="instantiates";
                else if (key.starts_with("configures:")) site.reason="configures";
                else if (key.starts_with("conflicts_with:")) site.reason="conflicts_with";
                else if (key.starts_with("pio:jump:")) site.reason="jumps_to";
                else if (key.starts_with("infer:")) site.reason="inferred-local";
                else if (key.starts_with("swift:base:"))
                    site.reason=protocols.contains(id)?"implements":"inherits";
                else if (key.starts_with("emits:")) site.reason="emits";
                else if (key.starts_with("delegates_to:")) site.reason="delegates_to";
                else if (key.starts_with("invokes:")) site.reason="invokes";
                else if (key.starts_with("derives:")) site.reason="derives";
                else if (key.starts_with("reads:")) site.reason="reads";
                else if (key.starts_with("writes:")) site.reason="writes";
                else if (key.starts_with("rattle:fn:") && rattle_constructors.contains(id))
                    site.reason="uses";
                else if (key.starts_with("uses:")) site.reason="uses";
                else if (key.starts_with("contains:")) site.reason="contains";
                else if (key.starts_with("links:")) site.reason="links";
                else if (key.starts_with("includes:")) site.reason="includes";
                else if (key.starts_with("inherits:")) site.reason="inherits";
                else if (key.starts_with("implements:")) site.reason="implements";
                else site.reason="lexical-candidate";
                graph.edges.push_back({caller,id,std::move(site)});
            }
        }
    }
};
}

namespace ct {
// Provider identity doubles as a namespace for incremental lookup keys.
std::string extra_provider(std::string_view path) {
    if (auto name=lisp::provider(path); !name.empty()) return name;
    if (auto name=board_provider(path); !name.empty()) return name;
    if (auto name=hdl_provider(path); !name.empty()) return name;
    if (auto name=design_provider(path); !name.empty()) return name;
    if (path.ends_with(".pio")) return "native-pio";
    if (auto provider=template_provider(path); !provider.empty()) return provider;
    if (auto provider=ir::listing_provider(path); !provider.empty()) return provider;
    if (auto provider=ir_provider(path); !provider.empty()) return provider;
    if (auto provider=document_provider(path); !provider.empty()) return provider;
    if (path.ends_with(".mm")) return "native-objc";
    if (path.ends_with(".metal")) return "native-metal";
    if (path.ends_with(".c")) return "native-c";
    if (path.ends_with(".sh") || path.ends_with(".bash") || path.ends_with(".in") ||
        path=="APKBUILD" || path.ends_with("/APKBUILD")) return "native-shell";
    if (path.ends_with(".erl")) return "native-erlang";
    if (auto value=modern_provider(path); !value.empty()) return value;
    if (auto value=scripts_provider(path); !value.empty()) return value;
    if (auto value=markup_provider(path); !value.empty()) return value;
    if (auto value=business_provider(path); !value.empty()) return value;
    using extra::Language;
    switch (extra::language(path)) {
    case Language::js:return "native-javascript";
    case Language::ts:return "native-typescript";
    case Language::java:return "native-java";
    case Language::go:return "native-go";
    case Language::cpp:return "native-cpp";
    default:return {};
    }
}

// In semantic mode retain lexical containment even without the full outline.
// Both modes use identical call facts and never infer handler registration.
Facts scan_script(const File& file,const Project& project,Methods* methods,bool outline,ScriptArrows& arrows) {
    try {
        extra::Scanner scanner(file,&project,{},methods,&arrows);
        auto facts=scanner.run();
        if (!outline) scanner.link_callbacks(facts);
        return facts;
    } catch (const extra::Invalid&) {
        Facts failed;
        failed.errors=1;
        return failed;
    }
}

// Context and aliases live only for the lexical pass.
Facts scan_contextual(const File& file,const Project& project,const std::vector<Alias>& aliases,Methods* methods,
                      const std::vector<Include>& includes,const std::vector<MacroSignature>& macros) {
    try { return extra::Scanner(file,&project,aliases,methods).run(embedded::detect(file.path,includes),macros); }
    catch (const extra::Invalid&) {
        Facts failed;
        failed.errors=1;
        return failed;
    }
}

// Only Apple providers use build definitions outside the semantic C/C++ pass.
Facts scan_extra(const File& file,const std::vector<std::string>& defines) {
    if (auto language=lisp::provider(file.path); !language.empty()) return lisp::scan(file,std::move(language));
    if (!board_provider(file.path).empty()) return scan_board(file);
    if (!hdl_provider(file.path).empty()) return scan_hdl(file);
    if (!design_provider(file.path).empty()) return scan_design(file);
    if (file.path.ends_with(".pio")) return embedded::pio(file);
    if (!template_provider(file.path).empty()) return scan_template(file);
    if (auto provider=ir::listing_provider(file.path); !provider.empty()) return ir::scan_listing(file,provider);
    if (!ir_provider(file.path).empty()) return scan_ir(file);
    if (!document_provider(file.path).empty()) return scan_document(file);
    if (file.path.ends_with(".metal") || objective_c(file)) return scan_apple(file,defines);
    if (!modern_provider(file.path).empty()) return scan_modern(file);
    if (!scripts_provider(file.path).empty()) return scan_scripts(file);
    if (!markup_provider(file.path).empty()) return scan_markup(file);
    if (!business_provider(file.path).empty()) return scan_business(file);
    auto provider=extra_provider(file.path);
    if (provider=="native-shell") return scan_shell(file);
    if (provider=="native-erlang") return scan_erlang(file);
    if (provider=="native-java") return scan_java(file);
    if (provider.empty()) throw std::invalid_argument("unsupported language");
    try { return extra::Scanner(file).run(); }
    catch (const extra::Invalid&) {
        Facts rejected;
        rejected.errors=1;
        return rejected;
    }
}

std::unique_ptr<Resolver> extra_resolver() { return std::make_unique<extra::Binder>(); }
}
