// Lexical providers share a bounded tokenizer and the existing extra-provider binder.
#include "modern_grouped.hpp"
#include "scripts_lexer.hpp"
#include "wire.hpp"
#include <unordered_map>
#include <unordered_set>

namespace ct::scripts {
constexpr Id outside=UINT32_MAX;

class Collector {
protected:
    const File& file;
    const Lang lang;
    const String provider,prefix;
    const std::vector<Token> tokens;
    Writer declarations,references;
    Facts facts;
    size_t budget=32*1024*1024;

    View at(size_t i) const {
        return i<tokens.size() && !tokens[i].literal ? tokens[i].text : View{};
    }
    bool word(size_t i) const { return i<tokens.size() && tokens[i].identifier; }
    bool literal(size_t i) const { return i<tokens.size() && tokens[i].literal; }
    bool line_start(size_t i) const { return !i || tokens[i-1].line!=tokens[i].line; }
    bool insensitive() const { return basic(lang) || lang==Lang::ps || lang==Lang::delphi; }
    bool is(size_t i,View value) const {
        return insensitive() ? equal_fold(at(i),value) : at(i)==value;
    }
    String canonical(View text) const {
        String value(text);
        if (insensitive()) for (char& c:value) c=lower(c);
        return value;
    }

    // Bound expansion from long paths and owner names even on adversarial inputs.
    void charge(size_t bytes) {
        if (bytes>budget) throw Invalid{};
        budget-=bytes;
    }

    // Match names without inferring dynamic argument expansion or type overloads.
    void advertise(Id id,const String& key) {
        charge(key.size()*2+32);
        declarations.number(id);
        declarations.text(key);
        declarations.number(0);
        declarations.number(UINT32_MAX);
        facts.provides.push_back(key);
    }

    // Reserve the local caller ID before scanning its body, including recursion.
    Id declare(size_t n,const String& key,bool method=false) {
        auto& t=tokens[n];
        charge(file.path.size()+2*t.text.size()+128);
        Id id=Id(facts.nodes.size());
        facts.nodes.push_back({file.path,t.line,t.column,String(t.text),
                               method ? "method" : "function",String(t.text)+"()",provider});
        advertise(id,key);
        return id;
    }

    // Empty keys preserve an unknown site without risking a global name match.
    void reference(Id caller,size_t n,const String& key) {
        auto& t=tokens[n];
        charge(2*key.size()+t.text.size()+32);
        references.number(caller);
        references.number(t.line);
        references.number(t.column);
        references.text(t.text);
        references.text(key);
        references.number(0);
        if (!key.empty()) facts.requires_keys.push_back(key);
    }

    // Stable, unique keys make update invalidation independent of discovery order.
    Facts finish() {
        for (auto* keys:{&facts.provides,&facts.requires_keys}) {
            std::sort(keys->begin(),keys->end());
            keys->erase(std::unique(keys->begin(),keys->end()),keys->end());
        }
        facts.declarations=std::move(declarations.data);
        facts.references=std::move(references.data);
        return std::move(facts);
    }
public:
    Collector(const File& f,const Rule& r):file(f),lang(r.lang),provider(r.provider),
        prefix(provider+":"+std::to_string(f.path.size())+":"+f.path+":"),
        tokens(Lexer(f.text,lang).run()) {}
};

class Lua final : public Collector {
    struct Binding { String direct,member; };
    struct Block {
        Id caller;
        bool repeat;
        std::unordered_map<View,Binding> locals;
        size_t pending_for=none;
        size_t expressions=0;
        size_t class_name=none;
    };
    std::vector<Block> blocks{{outside,false,{}}};
    std::vector<size_t> tables;

    // A nearer parameter or unknown value hides every outer declaration of that name.
    const Binding* lookup(View ident) const {
        for (auto it=blocks.rbegin();it!=blocks.rend();++it) {
            auto found=it->locals.find(ident);
            if (found!=it->locals.end()) return &found->second;
        }
        return nullptr;
    }

    // Store a stable lookup digest, not the bytes of a require literal. This is
    // an identity hint for the lexical binder, never a security boundary.
    static String module(View path) {
        uint64_t hash=14695981039346656037ULL;
        for (unsigned char c:path) hash=(hash^c)*1099511628211ULL;
        return "lua:module:"+std::to_string(hash)+":";
    }

    // Only the last suffix is optional. A pair of same-stem modules remains
    // ambiguous to the binder, irrespective of file enumeration order.
    View stem() const {
        View path=file.path;
        return path.substr(0,path.rfind('.'));
    }

    // Resolve script.Parent.X and children of init.lua in a source tree.
    // Dynamic indexing, aliased script roots and traversal above root are unknown.
    String roblox(size_t script,size_t end) const {
        if (lookup("script") || end-script>64) return {};
        View path=stem();
        if (path=="init") path={};
        else if (path.ends_with("/init")) path.remove_suffix(5);
        size_t i=script+1;
        while (i+1<end && at(i)=="." && at(i+1)=="Parent") {
            if (path.empty()) return {};
            auto slash=path.rfind('/');
            path=slash==none ? View{} : path.substr(0,slash);
            i+=2;
        }
        if (i==end || path.size()>4096) return {};
        String target(path);
        for (;i<end;i+=2) {
            if (at(i)!="." || !word(i+1) || at(i+1)=="Parent") return {};
            if (!target.empty()) target+='/';
            target+=at(i+1);
        }
        return module(target);
    }

    // Match an entire static require value. A chained call or field access
    // yields another value and must not grant the alias this module's methods.
    String imported(size_t value) const {
        if (at(value)!="require" || lookup("require")) return {};
        size_t spec=value+1;
        bool wrapped=at(spec)=="(";
        size_t end=wrapped ? tokens[spec].mate : spec;
        if (end+1<tokens.size() && at(end+1)!=";") {
            auto next=at(end+1);
            if (!line_start(end+1) || next=="." || next==":" || next=="(" || next=="[") return {};
        }
        if (wrapped) {
            ++spec;
            if (at(spec)=="script") return roblox(spec,end);
            if (spec+1!=end) return {};
        }
        if (!literal(spec)) return {};
        View text=tokens[spec].text;
        if (text.size()<3 || text.size()>514 || text.front()=='[' || text.front()=='`') return {};
        text=text.substr(1,text.size()-2);
        if (text.front()=='.' || text.back()=='.' || text.find("..")!=none) return {};
        String path;
        for (char c:text) {
            if (!alpha(c) && !digit(c) && c!='.' && c!='-') return {};
            path+=c=='.' ? '/' : c;
        }
        return module(path);
    }

    // Return the first token after a type pack. Skip nested tuple and table
    // types using lexer pairs and bound scanning of malformed instantiations.
    size_t generic_end(size_t i) const {
        if (at(i)!="<") return i;
        size_t depth=0;
        for (size_t j=i;j<tokens.size() && j-i<512;++j) {
            View t=at(j);
            if (t=="<") ++depth;
            else if (t==">" && --depth==0) return j+1;
            else if (t=="(" || t=="{" || t=="[") j=tokens[j].mate;
        }
        return i;
    }

    // Bind only the first name of each argument. Names inside annotations
    // such as (x: f, cb: (a: T) -> U) do not shadow outer functions.
    void parameters(size_t open) {
        size_t end=tokens[open].mate;
        for (size_t j=open+1;j<end;++j) {
            if ((j==open+1 || at(j-1)==",") && word(j)) blocks.back().locals[at(j)]={};
            if (at(j)=="(" || at(j)=="{" || at(j)=="[") j=tokens[j].mate;
            else if (at(j)=="<") {
                size_t after=generic_end(j);
                if (after>j) j=after-1;
            }
        }
    }

    // Consume only a type in a known annotation position. A typeof operand
    // here is unevaluated, whereas typeof in an initializer is a real call.
    size_t type_end(size_t i) const {
        size_t start=i;
        while (i<tokens.size() && i-start<512) {
            auto part=at(i);
            if (part=="(" || part=="{") i=tokens[i].mate+1;
            else if (part=="typeof" && at(i+1)=="(") i=tokens[i+1].mate+1;
            else if (word(i) || literal(i)) {
                ++i;
                while (at(i)=="." && word(i+1)) i+=2;
                i=generic_end(i);
            } else break;
            if (at(i)=="?") ++i;
            if (at(i)!="|" && at(i)!="&" && at(i)!="->") break;
            ++i;
        }
        return i;
    }

    // A typed local can have a tuple, callback or generic type between its
    // name and initializer. Only skip a complete annotation with a separator.
    size_t separator(size_t name) const {
        if (at(name+1)!=":") return name+1;
        auto j=type_end(name+2);
        if (at(j)=="=" || at(j)==",") return j;
        return name+1;
    }

    // Track plain locals and local table aliases. A fresh table has its own
    // namespace, distinct even from a same-named table in an outer scope.
    size_t local(size_t i) {
        if (!word(i+1) || at(i+1)=="function") return i;
        size_t n=i+1;
        do {
            size_t sep=separator(n);
            String source=(n==i+1 && at(sep)=="=") ? imported(sep+1) : String{};
            auto& binding=blocks.back().locals[at(n)];
            // Give every name in "local a,b = {},{}" its own lexical identity.
            // A later function assignment can then satisfy earlier references.
            String id=std::to_string(n);
            binding.direct=source.empty() ? prefix+"local:"+id : source+"()";
            binding.member=std::move(source);
            if (binding.member.empty()) binding.member=prefix+"table:"+id+":";
            charge(binding.direct.size()+binding.member.size()+64);
            if (at(sep)!=",") {
                if (n==i+1 && at(sep)=="=" && at(sep+1)=="function")
                    return function(sep+1,n);
                return sep-1;
            }
            n=sep+1;
        } while (word(n));
        return n-1;
    }

    // Resolve bounded, explicit table chains. Never infer a dynamic receiver
    // from an expression such as factory().name or table[index].name.
    String address(size_t n) const {
        if (at(n-1)=="." || at(n-1)==":") {
            size_t base=n;
            while (at(base-1)=="." || at(base-1)==":") {
                if (!word(base-2) || n-base>=24) return {};
                base-=2;
            }
            auto b=lookup(at(base));
            String owner=b ? b->member : prefix+"global-table:"+String(at(base))+":";
            if (owner.empty()) return {};
            for (size_t j=base+2;j<n;j+=2) owner+=String(at(j))+".";
            return owner+String(at(n));
        }
        if (auto b=lookup(at(n))) return b->direct;
        return prefix+"global:"+String(at(n));
    }

    // Only direct fields in a final top-level return table form the module API.
    bool returned_table(size_t brace) const {
        if (tables.size()!=1 || blocks.size()!=1 || at(brace-1)!="return") return false;
        auto end=tokens[brace].mate+1;
        return end==tokens.size() || (end+1==tokens.size() && at(end)==";");
    }

    // Recognize function f(), function T:f(), local f = function() and T.f = function().
    // Anonymous bodies start an isolated scope with no invented caller.
    size_t function(size_t i,size_t n=none) {
        size_t open=i+1;
        if (word(open)) {
            n=open++;
            while ((at(open)=="." || at(open)==":") && word(open+1)) {
                n=open+1;
                open+=2;
            }
        } else if (n==none && at(i-1)=="=" && word(i-2)) n=i-2;
        open=generic_end(open);
        if (at(open)!="(") throw Invalid{};
        Id caller=outside;
        String self;
        if (n!=none) {
            bool field=!tables.empty() && i>n && (at(n-1)=="{" || at(n-1)=="," || at(n-1)==";");
            bool member=field || at(n-1)=="." || at(n-1)==":";
            bool local_name=at(i-1)=="local" || (i>n && at(n-1)=="local");
            String key=address(n);
            if (blocks.back().class_name!=none && n==i+1 && !local_name) {
                member=true;
                String owner=prefix+"class:"+std::to_string(blocks.back().class_name)+":";
                key=owner+String(at(n));
                if (at(open+1)=="self") self=owner;
            } else if (field) {
                size_t brace=tables.back();
                auto b=at(brace-1)=="=" ? lookup(at(brace-2)) : nullptr;
                String owner=b && !b->member.empty() ? b->member :
                    prefix+"constructor:"+std::to_string(brace)+":";
                key=(returned_table(brace) ? module(stem()) : owner)+String(at(n));
            } else if (local_name || key.empty()) {
                key=prefix+"local:"+std::to_string(n);
                if (!member) blocks.back().locals[at(n)]={key,{}};
            }
            caller=declare(n,key,member);
            if (member && at(n-1)==":" && key.size()>at(n).size())
                self=key.substr(0,key.size()-at(n).size());
        }
        // Luau declaration files have signatures without executable bodies.
        bool signature=i && at(i-1)=="declare" && line_start(i-1) && n==i+1;
        if (!signature) {
            blocks.push_back({caller,false,{}});
            parameters(open);
            if (!self.empty() && (at(n-1)!=":" || !blocks.back().locals.contains("self")))
                blocks.back().locals["self"]={{},self};
        }
        size_t close=tokens[open].mate;
        return at(close+1)==":" ? type_end(close+2)-1 : close;
    }

    // Export top-level returns of a local function or a known table. The file
    // path, rather than the name of the local variable, names its public API.
    void exports(size_t n) {
        if (n+1!=tokens.size() && !(n+2==tokens.size() && at(n+1)==";")) return;
        auto binding=lookup(at(n));
        if (!binding || !binding->direct.starts_with(prefix)) return;
        String key=module(stem());
        for (Id id=0;id<facts.nodes.size();++id) {
            if (facts.provides[id]==binding->direct) advertise(id,key+"()");
            else if (!binding->member.empty() && facts.provides[id]==binding->member+facts.nodes[id].name)
                advertise(id,key+facts.nodes[id].name);
        }
    }

    // Lua evaluates the iterator or numeric bounds before making the loop
    // names local. Keep nested function blocks independent while waiting for do.
    void loop_body() {
        size_t name=blocks.back().pending_for;
        blocks.back().pending_for=none;
        blocks.push_back({blocks.back().caller,false,{}});
        if (name==none) return;
        while (word(name)) {
            blocks.back().locals[at(name)]={};
            if (at(name+1)!=",") break;
            name+=2;
        }
    }

    // Luau permits exported and open classes in both suffixes. Scope methods by declaration
    // site because a nested or sibling class can reuse the same name.
    size_t class_name(size_t i) const {
        if (!line_start(i)) return none;
        if (at(i)=="local" || at(i)=="export") ++i;
        if (at(i)=="open") ++i;
        if (at(i)=="class" && word(i+1) && !line_start(i+1)) return i+1;
        return none;
    }

    // Luau's expression branches have no closing end. Count them within
    // the current scope so nested function bodies keep statement semantics.
    bool expression_branch(size_t& i) {
        auto& pending=blocks.back().expressions;
        auto t=at(i);
        if (t=="if") {
            auto prev=at(i-1);
            bool operand=prev.size()==1 && View("=([{,+-*/%^#").find(prev[0])!=none;
            // A wildcard global declaration ends with '*', while '...' is a
            // complete vararg expression. Neither operator needs a right operand.
            if (prev=="*" && (at(i-2)=="global" ||
                (at(i-2)==">" && at(i-4)=="<" && at(i-5)=="global"))) operand=false;
            bool concat=prev=="." && at(i-2)=="." && at(i-3)!=".";
            if (pending || operand || prev=="==" || concat ||
                prev=="return" || prev=="and" || prev=="or" || prev=="not" || prev=="if" ||
                prev=="elseif" || prev=="while" || prev=="until" || prev=="in") ++pending;
        }
        if (!pending) return false;
        if (t=="else") {
            // "else if" starts another conditional expression in the tail.
            if (at(i+1)=="if") ++i;
            else --pending;
            return true;
        }
        if (t=="end" || t=="until") throw Invalid{};
        return t=="then" || t=="elseif";
    }

    // Calls with string and table arguments do not require parentheses in Lua.
    bool call(size_t i) const {
        static const std::unordered_set<View> keywords{
            "if","then","elseif","else","for","while","repeat","until","end","do",
            "in","local","return","break","not","and","or","goto","nil","true","false"};
        if (!word(i) || keywords.contains(at(i))) return false;
        if (at(i+1)=="<" && at(i+2)=="<") return at(generic_end(i+1))=="(";
        return at(i+1)=="(" || at(i+1)=="{" || literal(i+1) ||
               syntax::grouped_call(tokens,i,tokens.size())!=i;
    }
public:
    using Collector::Collector;

    // Bind sequentially to respect lexical local visibility. 'do' opens loop
    // bodies, so 'for' and 'while' do not push a second block.
    Facts run() {
        for (size_t i=0;i<tokens.size();++i) {
            if (blocks.size()>128) throw Invalid{};
            View text=at(i);
            if (expression_branch(i)) continue;
            if (text=="{") tables.push_back(i);
            else if (text=="}") tables.pop_back();
            else if (text=="function") i=function(i);
            else if (text=="::" && at(i+1)=="typeof" && at(i+2)=="(") i=tokens[i+2].mate;
            else if (text=="type" && word(i+1) && at(i+2)=="=") i=type_end(i+3)-1;
            else if (size_t name=class_name(i);name!=none) {
                blocks.push_back({outside,false,{}});
                blocks.back().class_name=name;
                i=name;
            } else if (text=="local") i=local(i);
            else if (text=="for") blocks.back().pending_for=i+1;
            else if (text=="do") loop_body();
            else if (text=="then" || text=="repeat")
                blocks.push_back({blocks.back().caller,text=="repeat",{}});
            else if (text=="end" || text=="until" || text=="else" || text=="elseif") {
                if (blocks.size()==1 || blocks.back().repeat!=(text=="until")) throw Invalid{};
                blocks.pop_back();
                if (text=="else") blocks.push_back({blocks.back().caller,false,{}});
            } else if (text=="return" && blocks.size()==1 && word(i+1)) exports(i+1);
            else if (blocks.back().caller!=outside && call(i))
                reference(blocks.back().caller,i,address(i));
        }
        if (blocks.size()!=1 || blocks.back().expressions) throw Invalid{};
        return finish();
    }
};

// Shared scope stack for the smaller providers. A frame closes by a matched
// brace, an indentation boundary, a line boundary, or an explicit end keyword.
class Procedures final : public Collector {
    struct Frame {
        Id caller=outside;
        View owner;
        size_t limit=none;
        Id indent=0;
    };
    std::vector<Frame> stack{Frame{}};
    std::unordered_map<Id,std::unordered_set<String>> parameters;

    bool start(size_t i) const { return line_start(i) || at(i-1)==";"; }

    // Scope names and routine identifiers are the only retained signature parts.
    String key(View owner,View name) const {
        return prefix+canonical(owner)+":"+canonical(name);
    }

    // A statement-sized body ends before the next statement or physical line.
    size_t statement_end(size_t i) const {
        while (i<tokens.size() && at(i)!=";" && !line_start(i)) ++i;
        return i;
    }

    // Retain only parameter names. Types, defaults and nested parameter
    // expressions are not additional bindings. Reuse the caller ID across
    // nested control blocks without copying an entire shadow set.
    void formals(Id id,size_t name) {
        if (!(basic(lang) || lang==Lang::r || lang==Lang::gd || lang==Lang::matlab ||
              lang==Lang::delphi || lang==Lang::ruby)) return;
        size_t open=name+(lang==Lang::r ? 3 : 1);
        if (at(open)!="(") return;
        auto end=tokens[open].mate;
        for (size_t i=open+1;i<end;++i) {
            if (basic(lang)) {
                while (is(i,"optional") || is(i,"byref") || is(i,"byval") || is(i,"paramarray")) ++i;
            } else if (lang==Lang::delphi && (is(i,"var") || is(i,"const") || is(i,"out"))) ++i;
            if (i<end && word(i)) {
                charge(at(i).size()+48);
                parameters[id].insert(canonical(at(i)));
            }
            while (i<end && at(i)!="," && at(i)!=";") {
                if (tokens[i].mate!=none && tokens[i].mate>i) i=tokens[i].mate;
                ++i;
            }
        }
    }

    // Open a named routine. Declarations never consume a preceding caller's body.
    void enter(size_t name,View owner,size_t limit=none,Id indent=0) {
        Id id=declare(name,key(owner,at(name)),!owner.empty());
        formals(id,name);
        stack.push_back({id,owner,limit,indent});
    }

    // Exclude declaration controls and literals. A bare argument after a
    // PowerShell command is not itself another command.
    bool invocation(size_t i) const {
        if (at(i-1)=="$" || at(i-1)=="@" || at(i-1)=="%") return false;
        if (is(i,"if") || is(i,"for") || is(i,"while") || is(i,"return") ||
            is(i,"switch") || is(i,"catch") || is(i,"function") || is(i,"until")) return false;
        // BASIC labels share the bare-command position. A same-named Sub
        // must only receive actual calls, never a label or a GoTo site.
        if (basic(lang) && ((line_start(i) && at(i+1)==":" && !line_start(i+1)) ||
            is(i,"goto") || (is(i,"go") && is(i+1,"to")) || is(i,"exit"))) return false;
        if (lang==Lang::perl && at(i-1)=="&" && at(i-2)!="\\" && at(i-2)!="&") return true;
        if (lang==Lang::ps)
            return at(i-1)=="&" || start(i) || at(i-1)=="(" || at(i-1)=="{" || at(i-1)=="|" ||
                   at(i-1)=="=" || is(i-1,"return") || (at(i-1)=="." && at(i+1)=="(");
        if (at(i+1)=="(") return true;
        if (lang==Lang::r) {
            auto open=syntax::grouped_call(tokens,i,tokens.size(),false);
            return open!=i && tokens[open].line==tokens[open-1].line;
        }
        if (basic(lang)) return is(i-1,"call") || (start(i) && at(i+1)!="=");
        if (lang==Lang::delphi) return at(i+1)==";" && (start(i) || is(i-1,"begin") || is(i-1,"then"));
        if (lang==Lang::ruby) return (start(i) || at(i-1)=="return" || at(i-1)==".") && at(i+1)!="=";
        return false;
    }

    // Match explicit class names and self-style receivers only. A qualified
    // call never falls back to a global declaration on a missing receiver.
    void call(size_t i) {
        auto scope=stack.back();
        if (scope.caller==outside || !word(i)) return;
        // A bare assignment binds a local. Only an explicit self receiver
        // can safely select the local writer rather than a same-named reader.
        bool writer=lang==Lang::ruby && at(i-2)=="self" && at(i-1)=="." && at(i+1)=="=";
        if (!writer && !invocation(i)) return;
        View owner=scope.owner;
        if (at(i-1)=="." || at(i-1)=="::" || at(i-1)=="->") {
            if (!word(i-2) || at(i-3)==".") return;
            bool module=lang==Lang::elixir && at(i-2)=="__MODULE__";
            if (!module && !is(i-2,"self") && !is(i-2,"this") && !is(i-2,"me")) owner=at(i-2);
            else if (owner.empty() && lang!=Lang::gd && lang!=Lang::ruby) return;
        } else if (lang!=Lang::ruby || at(i+1)!="(") {
            auto names=parameters.find(scope.caller);
            if (names!=parameters.end() && names->second.contains(canonical(at(i)))) return;
        }
        // Only record bare commands when a matching declaration exists. This
        // avoids treating arbitrary statement words and built-ins as symbols.
        String lookup=key(owner,at(i));
        if (writer) lookup+='=';
        if (at(i+1)!="(") {
            charge(lookup.size()+32);
            bare.push_back({scope.caller,i,std::move(lookup)});
        } else reference(scope.caller,i,lookup);
    }
    struct Pending { Id caller; size_t token; String key; };
    std::vector<Pending> bare;

    // R, Perl and PowerShell bodies use braces. R also permits a single expression.
    size_t braced(size_t i) {
        bool ps=lang==Lang::ps;
        if (lang==Lang::perl && at(i)=="package" && word(i+1)) {
            stack.back().owner=at(i+1);
            return i+1;
        }
        if (ps && is(i,"class") && word(i+1) && at(i+2)=="{") {
            stack.push_back({outside,at(i+1),tokens[i+2].mate,0});
            return i+2;
        }
        size_t n=none,body=none;
        if (lang==Lang::r && (at(i)=="function" || at(i)=="\\") && at(i+1)=="(" &&
            (at(i-1)=="<-" || at(i-1)=="=") && word(i-2)) {
            n=i-2;
            body=i+1;
        } else if (((lang==Lang::perl && at(i)=="sub") || (ps && is(i,"function"))) && word(i+1)) {
            n=i+1;
            body=i+2;
        } else if (ps && stack.back().caller==outside && !stack.back().owner.empty() &&
                   word(i) && at(i+1)=="(") {
            n=i;
            body=i+1;
        }
        if (n==none) return i;
        if (at(body)=="(") body=tokens[body].mate+1;
        if (at(body)=="{") {
            enter(n,stack.back().owner,tokens[body].mate);
            return body;
        }
        if (lang==Lang::r && body<tokens.size()) {
            enter(n,stack.back().owner,statement_end(body+1));
            return body-1;
        }
        return i;
    }

    // Visual Basic uses explicit End Sub/Function and End Class/Module pairs.
    size_t visual_basic(size_t i) {
        // Exit Sub/Function cannot open a new procedure at the first
        // identifier on the following line, even directly before End Sub.
        if (i+1>=tokens.size() || line_start(i+1)) return i;
        if (is(i,"exit") && (is(i+1,"sub") || is(i+1,"function"))) return i+1;
        if (is(i,"end") && (is(i+1,"sub") || is(i+1,"function") || is(i+1,"class") || is(i+1,"module"))) {
            if (stack.size()>1) stack.pop_back();
            return i+1;
        }
        if (!word(i+1)) return i;
        if (is(i,"class") || is(i,"module")) {
            stack.push_back({outside,at(i+1)});
            return i+1;
        }
        if (is(i,"sub") || is(i,"function")) {
            enter(i+1,stack.back().owner);
            return at(i+2)=="(" ? tokens[i+2].mate : i+1;
        }
        return i;
    }

    // GDScript uses indentation for class and function boundaries. A static
    // modifier belongs to the declaration's indentation, not its name column.
    size_t gdscript(size_t i) {
        if (at(i)=="class" && word(i+1)) {
            stack.push_back({outside,at(i+1),none,tokens[i].column});
            return i+1;
        }
        if (at(i)!="func" || !word(i+1) || at(i+2)!="(") return i;
        auto start=i-(at(i-1)=="static");
        enter(i+1,stack.back().owner,none,tokens[start].column);
        return tokens[i+2].mate;
    }

    // Look past a Pascal signature and optional local variables. Interface
    // prototypes and forward/external declarations do not have a body.
    size_t delphi(size_t i) {
        if (is(i,"end")) {
            if (stack.size()>1) stack.pop_back();
            return i;
        }
        if (is(i,"procedure") || is(i,"function")) {
            size_t n=i+1;
            if (!word(n)) return i;
            View owner;
            if (at(n+1)=="." && word(n+2)) { owner=at(n); n+=2; }
            for (size_t j=n+1;j<tokens.size() && j-n<256;++j) {
                if (is(j,"begin")) { enter(n,owner); return j; }
                if (is(j,"end") || is(j,"procedure") || is(j,"function") || is(j,"forward") ||
                    is(j,"external") || is(j,"implementation")) break;
                if (at(j)=="(") j=tokens[j].mate;
            }
            return n;
        }
        if (is(i,"begin") || is(i,"case") || is(i,"try")) stack.push_back(stack.back());
        return i;
    }

    // MATLAB may put an output name or a bracketed output list before '='.
    size_t matlab(size_t i) {
        if (!start(i) && at(i-1)!=",") return i;
        auto s=at(i);
        if (s=="end" && at(i+1)!=")" && at(i+1)!="]" && at(i+1)!=",") {
            if (stack.size()>1) stack.pop_back();
        } else if (s=="classdef" && word(i+1)) {
            stack.push_back({outside,at(i+1)});
            return i+1;
        } else if (s=="function") {
            size_t n=i+1;
            if (at(n)=="[") n=tokens[n].mate;
            if (at(n+1)=="=") n+=2;
            if (word(n)) {
                enter(n,stack.back().owner);
                return at(n+1)=="(" ? tokens[n+1].mate : n;
            }
        } else if (s=="if" || s=="while" || s=="for" || s=="switch" || s=="try" ||
                   s=="methods" || s=="properties") stack.push_back(stack.back());
        return i;
    }

    // Ruby and Elixir share end-delimited scopes but use different block openers.
    size_t ended(size_t i) {
        bool ruby=lang==Lang::ruby;
        View s=at(i);
        if (s=="end") {
            if (stack.size()>1) stack.pop_back();
            return i;
        }
        if (((ruby && (s=="class" || s=="module")) || (!ruby && s=="defmodule")) && word(i+1)) {
            stack.push_back({outside,at(i+1)});
            return !ruby && at(i+2)=="do" ? i+2 : i+1;
        }
        if ((s=="def" || (!ruby && s=="defp")) && word(i+1)) {
            size_t n=i+1;
            if (ruby && at(n)=="self" && at(n+1)==".") n+=2;
            if (!word(n)) return i;
            size_t last=at(n+1)=="(" ? tokens[n+1].mate : n;
            if (ruby) {
                if (at(last+1)=="=") {
                    enter(n,stack.back().owner,statement_end(last+2));
                    return last+1;
                }
            } else {
                while (last+1<tokens.size() && last-n<256 && at(last+1)!="do") ++last;
                if (at(last+1)!="do") return i;
                ++last;
                if (at(last+1)==":") {
                    enter(n,stack.back().owner,statement_end(last+2));
                    return last+1;
                }
            }
            enter(n,stack.back().owner);
            return last;
        }
        if ((s=="do" && at(i+1)!=":") || (!ruby && s=="fn") ||
            (ruby && start(i) && (s=="if" || s=="unless" || s=="while" || s=="until" ||
                                 s=="for" || s=="case" || s=="begin"))) stack.push_back(stack.back());
        return i;
    }

    // Dispatch one declaration or scope boundary. Return the last consumed token.
    size_t scope(size_t i) {
        switch (lang) {
        case Lang::ps: case Lang::r: case Lang::perl:return braced(i);
        case Lang::vb: case Lang::vba:return visual_basic(i);
        case Lang::gd:return gdscript(i);
        case Lang::delphi:return delphi(i);
        case Lang::matlab:return matlab(i);
        case Lang::ruby: case Lang::elixir:return ended(i);
        default:throw Invalid{};
        }
    }
public:
    using Collector::Collector;

    // Resolve statement-form calls after all declarations, including later
    // procedures. The binder handles overloaded and duplicate names as ambiguous.
    Facts run() {
        for (size_t i=0;i<tokens.size();++i) {
            while (stack.size()>1 && (i>=stack.back().limit ||
                    (stack.back().indent && line_start(i) && tokens[i].column<=stack.back().indent)))
                stack.pop_back();
            if (stack.size()>128) throw Invalid{};
            auto last=scope(i);
            if (last==i) call(i);
            else i=last;
        }
        std::unordered_set<View> known(facts.provides.begin(),facts.provides.end());
        for (const auto& pending:bare)
            if (known.contains(pending.key)) reference(pending.caller,pending.token,pending.key);
        return finish();
    }
};
}

namespace ct {
// Keep dispatch and tokenization on the same extension table.
std::string scripts_provider(std::string_view path) {
    auto p=scripts::rule(path);
    return p ? std::string(p->provider) : std::string{};
}

// Reject malformed lexical regions atomically. No partial source record survives.
Facts scan_scripts(const File& file) {
    auto r=scripts::rule(file.path);
    if (!r) throw std::invalid_argument("unsupported script");
    try {
        if (r->lang==scripts::Lang::lua) return scripts::Lua(file,*r).run();
        return scripts::Procedures(file,*r).run();
    } catch (const SourceFailure& error) {
        return error.rejected();
    } catch (const scripts::Invalid&) {
        Facts result;
        result.errors=1;
        return result;
    }
}
}
