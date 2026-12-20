#include "documents.hpp"
#include <unordered_set>

namespace ct {
std::string ir_provider(std::string_view path) {
    if (path.ends_with(".il") || path.ends_with(".IL") || path.ends_with(".cil") || path.ends_with(".ilasm"))
        return "native-cil";
    if (path.ends_with(".ll") || path.ends_with(".llvm")) return "native-llvm";
    if (path.ends_with(".wat") || path.ends_with(".wast")) return "native-wat";
    if (path.ends_with(".s") || path.ends_with(".S") || path.ends_with(".asm") ||
        path.ends_with(".ASM") || path.ends_with(".nasm") || path.ends_with(".masm")) return "native-assembly";
    return {};
}
}

namespace ct::ir {
using namespace documents;
struct Token { View text; Id end=missing; };

// Preserve quoted symbol names only where the notation permits them.
// Other strings are opaque, even when they contain whole instructions.
class Lexer {
    View rest;
    const bool wat,cil;
    std::vector<Token> tokens;
    std::vector<Id> stack;

    void block(View start,View stop) {
        size_t depth=1;
        rest.remove_prefix(start.size());
        while (depth) {
            if (rest.empty()) throw Invalid{};
            if (rest.starts_with(stop)) { rest.remove_prefix(stop.size()); --depth; }
            else if (wat && rest.starts_with(start)) { rest.remove_prefix(start.size()); ++depth; }
            else rest.remove_prefix(1);
        }
    }

    // Pair delimiters once. Group jumps keep signature scans bounded.
    void add(View text) {
        if (tokens.size()>=1048576 || text.size()>2048) throw Invalid{};
        auto i=Id(tokens.size());
        if (text=="(" || text=="{" || text=="[") stack.push_back(i);
        if (text==")" || text=="}" || text=="]") {
            if (stack.empty()) throw Invalid{};
            auto& start=tokens[stack.back()];
            stack.pop_back();
            if ((text==")" && start.text!="(") || (text=="}" && start.text!="{") ||
                (text=="]" && start.text!="[")) throw Invalid{};
            start.end=i;
        }
        tokens.push_back({text});
    }

    void token() {
        char c=rest.front();
        if (space(c)) { rest.remove_prefix(1); return; }
        if ((cil && rest.starts_with("//")) || (!cil && !wat && c==';') || (wat && rest.starts_with(";;"))) {
            rest.remove_prefix(std::min(rest.size(),rest.find_first_of("\r\n")));
            return;
        }
        if (cil && rest.starts_with("/*")) { block("/*","*/"); return; }
        if (wat && rest.starts_with("(;")) { block("(;",";)"); return; }
        if (c=='"' || (cil && c==39)) {
            size_t n=1;
            while (n<rest.size() && rest[n]!=c) {
                if (rest[n]=='\\') ++n;
                ++n;
            }
            if (n>=rest.size()) throw Invalid{};
            bool symbol=(cil && c==39) || (!wat && !cil && !tokens.empty() && tokens.back().text=="@");
            auto label=symbol?rest.substr(1,n-1):View{};
            if (label=="(" || label==")" || label=="{" || label=="}" || label=="[" || label=="]")
                throw Invalid{};
            add(label);
            rest.remove_prefix(n+1);
            return;
        }
        size_t n=0;
        for (char x:rest) {
            if (!word(x) && x!='.' && x!='$' && x!='\x60' && !(cil && x=='/')) break;
            ++n;
        }
        if (!n) n=rest.starts_with("::")?2:1;
        add(rest.substr(0,n));
        rest.remove_prefix(n);
    }
public:
    Lexer(View text,View kind):rest(text),wat(kind=="native-wat"),cil(kind=="native-cil") {}
    std::vector<Token> run() {
        while (!rest.empty()) token();
        if (!stack.empty()) throw Invalid{};
        return std::move(tokens);
    }
};

class Scanner {
    const File& file;
    String lang;
    const std::vector<Token> tokens;
    const Id size;
    Output out;
    Lines positions;
    View at(Id i) const { return i<size?tokens[i].text:View{}; }
    Id next(Id i) const { return i<size && tokens[i].end!=missing?tokens[i].end+1:i+1; }
    Pos pos(Id i) { return positions.location(at(i)); }

    // WAT imports occupy function indices without defining a local body.
    // Keep each nested test module in a separate namespace. A func inside
    // a type declaration or table descriptor is never a new entry.
    void wat(Id begin,Id end,const String& prefix) {
        Id ordinal=0;
        for (Id i=begin;i<end;i=next(i)) {
            if (at(i)!="(") continue;
            if (at(i+1)=="module" && !begin) {
                wat(i+2,tokens[i].end,prefix+std::to_string(i)+":");
                continue;
            }
            if (at(i+1)=="import" && at(i+4)=="(" && at(i+5)=="func") {
                ++ordinal;
                continue;
            }
            if (at(i+1)!="func") continue;
            auto index=std::to_string(ordinal++);
            bool named=at(i+2).starts_with("$") && at(i+2).size()>1;
            Id j=i+2+Id(named);
            while (at(j)=="(" && at(j+1)=="export") j=next(j);
            if (at(j)=="(" && at(j+1)=="import") continue;
            auto name=named?String(at(i+2).substr(1)):"func["+index+"]";
            auto owner=out.node(pos(i+1+Id(named)),name,"function");
            out.define(owner,prefix+index);
            if (named) out.define(owner,prefix+String(at(i+2)));
            for (;j<tokens[i].end;++j) {
                if (at(j)!="call" && at(j)!="return_call") continue;
                auto dest=at(j+1);
                bool symbol=dest.starts_with("$") && dest.size()>1;
                if (dest.empty() || (!symbol && dest.find_first_not_of("0123456789")!=View::npos)) continue;
                out.use(owner,pos(j+1),dest.substr(size_t(symbol)),prefix+String(dest));
            }
        }
    }

    // Direct LLVM targets have an @ symbol before the operand list.
    // Never select a function passed as an argument of an indirect call.
    Id llvm_name(Id i,Id end) const {
        for (Id j=i+1;j<end && j-i<=128;j=next(j)) {
            if (at(j)=="@") return at(j+2)=="(" && !at(j+1).empty()?j+1:missing;
            if (at(j)=="%" && at(j+2)=="(") break;
            if (at(j)=="define" || at(j)=="declare" || at(j)=="call" || at(j)=="=" ||
                at(j)=="asm" || at(j)=="bitcast" || at(j)=="ret") break;
        }
        return missing;
    }

    // First identify private definitions so forward references stay local.
    void llvm() {
        struct Function { Id name,body; };
        std::vector<Function> functions;
        std::unordered_set<View> local;
        for (Id i=0;i<size;++i) {
            if (at(i)!="define" || at(i-1)=="@" || at(i-1)=="%") continue;
            auto name=llvm_name(i,size);
            if (name==missing) continue;
            Id body=next(name+1);
            while (body<size && body-name<4096 && at(body)!="{" && at(body)!="define" && at(body)!="declare")
                body=next(body);
            if (at(body)!="{") continue;
            for (Id j=i+1;j<name;++j)
                if (at(j)=="private" || at(j)=="internal") local.insert(at(name));
            functions.push_back({name,body});
            i=tokens[body].end;
        }
        auto key=[&](View name) {
            return (local.contains(name)?"llvm:file:"+file.path+":":"llvm:export:")+String(name);
        };
        for (auto fn:functions) {
            auto name=at(fn.name);
            auto owner=out.node(pos(fn.name),name,"function");
            out.define(owner,key(name));
            for (Id j=fn.body+1;j<tokens[fn.body].end;++j) {
                if (at(j)!="call" && at(j)!="invoke" && at(j)!="callbr") continue;
                if (at(j-1)=="%" || at(j-1)=="@") continue;
                auto target=llvm_name(j,tokens[fn.body].end);
                if (target!=missing) out.use(owner,pos(target),at(target),key(at(target)));
            }
        }
    }

    // Parameter names are optional in IL declarations. Canonicalize the
    // type and keep the owner to separate same-arity overloads and classes.
    String signature(Id open,bool declaration) const {
        auto end=tokens[open].end;
        String result="(";
        for (Id i=open+1;i<end;) {
            Id j=i;
            int depth=0;
            for (;j<end;j=next(j)) {
                if (at(j)=="<") ++depth;
                if (at(j)==">") --depth;
                if (!depth && at(j)==",") break;
            }
            auto last=j;
            if (declaration && last>i+1 && !at(last-1).empty() && word(at(last-1).front()) &&
                at(last-2)!="class" && at(last-2)!="valuetype" && at(last-2)!="unsigned" &&
                at(last-2)!="native" && (at(last-2)!="]" || at(last-3)=="[") && at(last-2)!="!") --last;
            if (i!=open+1) result+=',';
            for (Id p=i;p<last;++p) {
                if (at(p)=="[" && (at(p+1)=="in" || at(p+1)=="out" || at(p+1)=="opt")) {
                    p=tokens[p].end;
                    continue;
                }
                result+=at(p);
                if (result.size()>8192) throw Invalid{};
            }
            i=j+1;
        }
        return result+")";
    }

    // Ignore assembly-qualified references to a different assembly and
    // indirect calli. A callvirt edge names the declared slot only.
    void cil_calls(Id owner,Id begin,Id end) {
        for (Id i=begin;i<end;++i) {
            if (at(i)!="call" && at(i)!="callvirt" && at(i)!="newobj" && at(i)!="jmp") continue;
            for (Id j=i+1;j<end && j-i<=128;j=next(j)) {
                if (at(j)=="(") {
                    if (j>i+2 && !at(j-1).empty() && at(j-1)!=">") {
                        auto key="cil:::"+String(at(j-1))+signature(j,false);
                        out.use(owner,pos(j-1),at(j-1),key);
                        i=j;
                    }
                    break;
                }
                if (at(j)=="ret" || at(j)=="call" || at(j)=="callvirt") break;
                if (at(j)!="::") continue;
                auto name=at(j+1);
                if (at(j+2)!="(" || name.empty() || at(j-1).empty() || at(j-2)=="]" || at(j-1)==">") break;
                auto key="cil:"+String(at(j-1))+"::"+String(name)+signature(j+2,false);
                out.use(owner,pos(j+1),name,key);
                i=j+1;
                break;
            }
        }
    }

    // Walk namespace, class and method bodies. Metadata and locals are
    // skipped as groups. Never assign the next method's body to a prototype.
    void cil(Id begin,Id end,const String& scope,bool type,unsigned depth) {
        if (depth>64 || scope.size()>8192) throw Invalid{};
        for (Id i=begin;i<end;i=next(i)) {
            bool method=at(i)==".method";
            if (!method && at(i)!=".class" && at(i)!=".namespace") continue;
            Id body=i+1,name=missing;
            for (;body<end && body-i<4096 && at(body)!="{";body=next(body)) {
                if (method && at(body)=="(" && name==missing) name=body-1;
                if (!method && (at(body)=="extends" || at(body)=="implements") && name==missing) name=body-1;
                if (at(body)==".method" || at(body)==".class") break;
            }
            if (at(body)!="{") continue;
            if (!method && name==missing) name=body-1;
            if (name==missing || name<=i || at(name).empty()) { i=tokens[body].end; continue; }
            if (method) {
                auto label=scope+"::"+String(at(name))+signature(name+1,true);
                auto owner=out.node(pos(name),at(name),"method",label);
                out.define(owner,"cil:"+label);
                cil_calls(owner,body+1,tokens[body].end);
            } else {
                auto nested=scope.empty()?String(at(name)):scope+(type?"/":".")+String(at(name));
                if (at(i)==".class") out.node(pos(name),at(name),"class",nested);
                cil(body+1,tokens[body].end,nested,at(i)==".class",depth+1);
            }
            i=tokens[body].end;
        }
    }

public:
    explicit Scanner(const File& input):file(input),lang(ir_provider(file.path)),
        tokens(Lexer(file.text,lang).run()),size(Id(tokens.size())),out(file,lang),positions(file.text) {}
    Facts run() {
        if (lang=="native-wat") wat(0,size,"wat:"+file.path+":");
        else if (lang=="native-llvm") llvm();
        else cil(0,size,{},false,0);
        return out.finish();
    }
};
}

namespace ct {
Facts scan_ir(const File& file) {
    if (ir_provider(file.path)=="native-assembly") return scan_assembly(file);
    try { return ir::Scanner(file).run(); }
    catch (const symbols::Invalid&) {
        Facts failed;
        failed.errors=1;
        return failed;
    }
}
}
