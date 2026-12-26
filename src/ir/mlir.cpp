#include "listings.hpp"
#include "labels.hpp"
#include "token.hpp"
#include <algorithm>

namespace ct::ir {
namespace {
// Recognize MLIR's assembly form. Skip comments and keep strings opaque,
// including generic operation names. Quoted symbols retain their @ prefix.
class Tokens {
    View rest;
    std::vector<Id> open;
    std::vector<Token> tokens;

    static bool part(char c) { return word(c) || c=='.' || c=='$'; }

    // Consume a single span with its sigil so %call is never a call operation.
    View take() {
        size_t n=0;
        char first=rest.front();
        if (first=='@' || first=='%' || first=='^' || first=='!' || first=='#') ++n;
        if (n<rest.size() && rest[n]=='"') {
            ++n;
            while (n<rest.size() && rest[n]!='"') {
                if (rest[n]=='\\') ++n;
                ++n;
            }
            if (n>=rest.size()) throw Invalid{};
            ++n;
        } else {
            while (n<rest.size() && part(rest[n])) ++n;
            if (!n) ++n;
        }
        auto result=rest.substr(0,n);
        rest.remove_prefix(n);
        return result;
    }

    // Pair regions once to skip whole type, attribute and argument groups.
    void push(View text) {
        if (tokens.size()>=1048576 || (text.size()>2048 && !text.starts_with('"'))) throw Invalid{};
        auto i=Id(tokens.size());
        if (text=="(" || text=="[" || text=="{") open.push_back(i);
        if (text==")" || text=="]" || text=="}") {
            if (open.empty()) throw Invalid{};
            auto& start=tokens[open.back()];
            open.pop_back();
            if ((text==")" && start.text!="(") || (text=="]" && start.text!="[") ||
                (text=="}" && start.text!="{")) throw Invalid{};
            start.end=i;
        }
        tokens.push_back({text});
    }

public:
    explicit Tokens(View source):rest(source) {
        while (!rest.empty()) {
            if (space(rest.front())) rest.remove_prefix(1);
            else if (rest.starts_with("//")) rest.remove_prefix(std::min(rest.size(),rest.find_first_of("\r\n")));
            else push(take());
        }
        if (!open.empty()) throw Invalid{};
    }

    Id size() const { return Id(tokens.size()); }
    View operator[](Id i) const { return i<size()?tokens[i].text:View{}; }
    Id next(Id i) const { return i<size() && tokens[i].end!=missing?tokens[i].end+1:i+1; }
};

// Scope keys use length prefixes, including for quoted names containing '::'.
// A function in another file is outside this MLIR symbol table.
View name(View symbol) {
    auto result=symbol.substr(1);
    if (result.size()>=2 && result.starts_with('"')) result=result.substr(1,result.size()-2);
    return result;
}

String qualify(const String& scope,View symbol) {
    auto part=name(symbol);
    if (scope.size()+part.size()>8192) throw Invalid{};
    return scope+std::to_string(part.size())+":"+String(part);
}

bool function(View op) {
    return op=="func.func" || op=="llvm.func" || op=="gpu.func";
}

bool module(View op) {
    return op=="module" || op=="builtin.module" || op=="gpu.module";
}

class Mlir {
    Tokens t;
    Lines lines;
    Output& out;

    // Result types are a list, a scalar or a dialect type with parameters.
    // Paired tuples and dictionaries can themselves contain nested arrows.
    Id after_result(Id start,Id end) const {
        auto i=t.next(start);
        if (t[i]!="<") return i;
        Id depth=1;
        for (++i;i<end && i-start<4096;i=t.next(i)) {
            if (t[i]=="<") ++depth;
            if (t[i]==">" && t[i-1]!="-") {
                --depth;
                if (!depth) return i+1;
            }
        }
        return end;
    }

    // Only accept the header's own clauses. Searching ahead for the next
    // brace would turn an external prototype into the owner of a global.
    Id body(Id start,Id end) const {
        Id i=start;
        if (t[i]=="(") i=t.next(i);
        if (t[i]=="-" && t[i+1]==">") i=after_result(i+2,end);
        while (i<end && i-start<4096) {
            if (t[i]=="{") return i;
            if (t[i]=="kernel") ++i;
            else if (t[i]=="attributes" && t[i+1]=="{") i=t.next(i+1);
            else if ((t[i]=="workgroup" || t[i]=="private") && t[i+1]=="(") i=t.next(i+1);
            else break;
        }
        return missing;
    }

    // Only explicit @callee(...) or gpu.launch_func @module::@kernel.
    // SSA values, address materialization and attribute references are opaque.
    void call(Id owner,const String& scope,Id i) {
        bool launch=t[i]=="gpu.launch_func";
        ++i;
        if (t[i]=="fastcc" || t[i]=="ccc") ++i;
        if (!t[i].starts_with('@')) return;
        auto key=qualify(scope,t[i]);
        while (t[i+1]==":" && t[i+2]==":" && t[i+3].starts_with('@')) {
            i+=3;
            key=qualify(key,t[i]);
        }
        if (!launch && t[i+1]!="(") return;
        out.use(owner,lines.location(t[i]),name(t[i]),key);
    }

    // Read exactly the successor list. Block arguments may contain grouped
    // operands, and the next operation may itself start with a block label.
    void branch(Labels& labels,Id i,Id end) {
        auto op=t[i++];
        if (op=="cf.switch" || op=="llvm.switch") {
            auto limit=std::min(end,i+16);
            while (i<limit && t[i]!="[") ++i;
            if (i==limit) return;
            auto stop=t.next(i)-1;
            for (++i;i<stop;i=t.next(i))
                if (t[i].starts_with('^')) labels.jump(t[i],lines.location(t[i]));
            return;
        }
        bool conditional=op=="cf.cond_br" || op=="llvm.cond_br";
        if (conditional) {
            if (!t[i].starts_with('%') || t[i+1]!=",") return;
            i+=2;
        }
        for (int n=0;n<(conditional?2:1);++n) {
            if (!t[i].starts_with('^')) return;
            labels.jump(t[i],lines.location(t[i]));
            ++i;
            if (t[i]=="(") i=t.next(i);
            if (t[i]!=",") return;
            ++i;
        }
    }

    // An invoke through an SSA value has successors even without a direct
    // call target. Match the complete normal and exceptional successor pair.
    void invoke(Labels& labels,Id i,Id end) {
        if (t[i]=="fastcc" || t[i]=="ccc") ++i;
        if (!(t[i].starts_with('@') || t[i].starts_with('%')) || t[i+1]!="(") return;
        auto normal=t.next(i+1);
        if (t[normal]!="to" || !t[normal+1].starts_with('^')) return;
        auto unwind=normal+2;
        if (t[unwind]=="(") unwind=t.next(unwind);
        if (unwind+1>=end || t[unwind]!="unwind" || !t[unwind+1].starts_with('^')) return;
        labels.jump(t[normal+1],lines.location(t[normal+1]));
        labels.jump(t[unwind+1],lines.location(t[unwind+1]));
    }

    // Each region has its own labels. Nested regions still call from the
    // enclosing function, but cannot jump to another region's ^bb0.
    void region(Id owner,const String& scope,Id start,Id end,Id depth) {
        if (depth>64) throw Invalid{};
        Labels labels(owner);
        for (Id i=start;i<end;i=t.next(i)) {
            auto op=t[i];
            if (op=="{") {
                if (t[i-1]!="attributes") region(owner,scope,i+1,t.next(i)-1,depth+1);
            } else if (op.starts_with('^')) {
                // In "unwind ^bb : () -> ()" the colon starts the call type.
                if (t[i-1]=="unwind" || t[i-1]=="to") continue;
                auto after=t[i+1]=="("?t.next(i+1):i+1;
                if (t[after]!=":") continue;
                auto pos=lines.location(op);
                auto node=out.node(pos,name(op),"basic_block");
                out.local_link(owner,node,pos,"contains");
                labels.label(op,node);
            } else if (op=="func.call" || op=="call" || op=="llvm.call" || op=="llvm.invoke" ||
                       op=="gpu.launch_func") {
                call(owner,scope,i);
                if (op=="llvm.invoke") invoke(labels,i+1,end);
            } else if (op=="cf.br" || op=="llvm.br" || op=="cf.cond_br" || op=="llvm.cond_br" ||
                       op=="cf.switch" || op=="llvm.switch") {
                branch(labels,i,end);
            }
        }
        labels.finish(out);
    }

    // Module declarations can nest. Anonymous modules receive an internal
    // namespace so adjacent modules cannot accidentally resolve one another.
    void symbols_in(Id parent,const String& scope,Id start,Id end,Id depth) {
        if (depth>64) throw Invalid{};
        for (Id i=start;i<end;i=t.next(i)) {
            bool container=module(t[i]);
            if (!container && !function(t[i])) continue;
            Id id=i+1;
            if (container && !t[id].starts_with('@')) id=i;
            if (!container) {
                while (id<end && id-i<10 && (t[id]=="public" || t[id]=="private" || t[id]=="nested" ||
                       t[id]=="internal" || t[id]=="external" || t[id]=="fastcc" || t[id]=="linkonce_odr")) ++id;
                if (!t[id].starts_with('@') || t[id+1]!="(") continue;
            }
            auto brace=body(id+1,end);
            if (container && brace==missing) continue;
            auto pos=lines.location(t[id]);
            auto symbol=id==i?t[i]:name(t[id]);
            auto key=id==i?scope+"#"+std::to_string(i)+"/":qualify(scope,t[id]);
            auto kind=container?"module":brace==missing?"declaration":"function";
            auto node=out.node(pos,symbol,kind);
            if (parent!=missing) out.local_link(parent,node,pos,"contains");
            if (brace==missing) continue;
            auto close=t.next(brace)-1;
            if (container) symbols_in(node,key,brace+1,close,depth+1);
            else {
                out.define(node,key);
                region(node,scope,brace+1,close,depth+1);
            }
            i=close;
        }
    }

public:
    Mlir(const File& file,Output& output):t(file.text),lines(file.text),out(output) {}
    void run(const String& file) {
        symbols_in(missing,"mlir:"+std::to_string(file.size())+":"+file,0,t.size(),0);
    }
};
}

void mlir(const File& file,symbols::Output& out) {
    Mlir(file,out).run(file.path);
}
}
