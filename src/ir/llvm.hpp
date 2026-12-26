#pragma once
#include "labels.hpp"
#include "token.hpp"
#include <unordered_set>

namespace ct::ir {
// File-local textual IR analysis. Never execute LLVM or dereference a pointer.
class Llvm {
    const std::vector<Token>& tokens;
    const Id size;
    Output& out;
    Lines positions;
    const String scope;
    std::unordered_set<View> local;
    struct Item {
        Id name,begin,end;
        View kind;
        bool callable;
    };
    std::vector<Item> items;

    View at(Id i) const { return i<size?tokens[i].text:View{}; }
    Id next(Id i) const { return tokens[i].end==missing?i+1:tokens[i].end+1; }

    static bool numeric(View text) {
        return !text.empty() && text.find_first_not_of("0123456789")==View::npos;
    }
    // Borrow names without their sigils or quotes. Preserve LLVM byte escapes.
    // Numeric slots remain distinct from explicitly quoted decimal names.
    static View name(View text) {
        if (text.starts_with('@') || text.starts_with('%')) text.remove_prefix(1);
        if (text.starts_with('"') && text.size()>=2) {
            auto inner=text.substr(1,text.size()-2);
            if (!numeric(inner)) return inner;
        }
        return text;
    }
    static bool global(View text) {
        return text.starts_with('@') && !name(text).empty();
    }
    // Unnamed slots never cross module boundaries. The length-prefixed
    // path keeps a colon in a quoted spelling from changing the scope.
    String key(View symbol) const {
        if (numeric(symbol) || local.contains(symbol)) return scope+String(symbol);
        return "llvm:export:"+String(symbol);
    }

    // Accept only a literal callee followed by its arguments. Paired groups
    // skip function types and attributes without entering a callback operand.
    Id callee(Id start,Id end) const {
        for (Id i=start+1;i<end && i-start<=128;i=next(i)) {
            auto token=at(i);
            if (global(token)) return at(i+1)=="("?i:missing;
            // A named aggregate result can also precede a function type.
            if (token.starts_with('%') && at(i+1)=="(" && !global(at(next(i+1)))) break;
            if (token=="asm" || token=="bitcast" || token=="inttoptr" || token=="addrspacecast" ||
                token=="=" || token==":" || token=="define" || token=="declare" || token=="ret" ||
                token=="call" || token=="invoke" || token=="callbr") break;
        }
        return missing;
    }

    // A packed structure has an extra pair of angle brackets around the
    // paired braces. Skip either a type or a constant without entering it.
    Id header_part(Id i) const {
        if (at(i)=="<" && at(i+1)=="{") {
            auto close=next(i+1);
            if (at(close)==">") return close+1;
        }
        return next(i);
    }

    // A prototype is searchable but never supplies a callable binding.
    Id function(Id start) {
        auto id=callee(start,size);
        if (id==missing) return start+1;
        Id body=next(id+1);
        if (at(start)=="declare") {
            items.push_back({id,body,body,"declaration",false});
            return body;
        }
        while (body<size && body-id<4096 && at(body)!="{") {
            if (at(body)=="define" || at(body)=="declare" || at(body+1)=="=") break;
            if (at(body)=="prefix" || at(body)=="prologue") {
                // Both the declared type and the value can start with '{'.
                // A named type or zeroinitializer occupies just one token.
                Id type=body+1;
                if (type==size || at(type)=="define" || at(type)=="declare") break;
                Id value=header_part(type);
                if (value==size || at(value)=="define" || at(value)=="declare") break;
                body=header_part(value);
            } else body=next(body);
        }
        if (at(body)!="{") return start+1;
        for (Id i=start+1;i<id;i=next(i)) {
            if (at(i)=="private" || at(i)=="internal") local.insert(name(at(id)));
        }
        items.push_back({id,body+1,tokens[body].end,"function",true});
        return next(body);
    }

    // Recognize only aliases whose declared value type ends in a parameter list.
    // Data aliases and indirect function resolvers do not supply a direct callee.
    bool function_alias(Id begin,Id end) const {
        for (Id i=begin;i<end && at(i)!=",";i=next(i)) {
            if (at(i)=="(" && at(i-1)!="addrspace" && at(next(i))==",") return true;
        }
        return false;
    }

    // Jump over nested initializer groups. Stop at the next top-level symbol
    // or metadata assignment so debug records cannot acquire a data owner.
    Id data(Id id) {
        bool external=false;
        Id i=id+2;
        for (;i<size && i-id<=64;i=next(i)) {
            auto word=at(i);
            if (word=="global" || word=="constant" || word=="alias" || word=="ifunc") break;
            if (word=="define" || word=="declare" || at(i+1)=="=") return id+1;
            if (word=="private" || word=="internal") local.insert(name(at(id)));
            if (word=="external" || word=="extern_weak") external=true;
        }
        if (i>=size || i-id>64) return id+1;
        Id end=i+1;
        while (end<size && at(end)!="define" && at(end)!="declare" && at(end)!="module" &&
               at(end+1)!="=" && !(at(end)=="!" && at(end+2)=="=")) end=next(end);
        View kind=external?"declaration":at(i);
        bool callable=kind=="alias" && function_alias(i+1,end);
        items.push_back({id,i+1,end,kind,callable});
        return end;
    }

    // Every address operand has its own dependency, even if the target
    // currently lives in another module or is unresolved.
    void operand(Id owner,Id i,bool call=false) {
        auto symbol=name(at(i));
        auto binding=key(symbol);
        if (!call) binding.insert(0,"uses:");
        out.use(owner,positions.location(symbol),symbol,binding);
    }

    // Branch operands use "label %name". Restrict nested lists to switch,
    // indirectbr and exception destinations, excluding ordinary call arguments.
    void destination(Labels& blocks,Id i) {
        if (at(i)!="label" || !at(i+1).starts_with('%')) return;
        auto target=name(at(i+1));
        if (!target.empty()) blocks.jump(target,positions.location(target));
    }

    // LLVM metadata tuples, constructors and debug records describe the
    // program. Their payloads are not executable references.
    bool metadata(Id group) const {
        if (at(group-1)=="!") return true;
        if (at(group)!="(") return false;
        return at(group-2)=="!" || (at(group-2)=="#" && at(group-1).starts_with("dbg_"));
    }

    // Walk nested address constants without recursion. In destination lists
    // only immediate label operands count, never labels in an operand bundle.
    void addresses(Id owner,Id begin,Id end,Labels* list=nullptr) {
        Id top=begin;
        for (Id i=begin;i<end;++i) {
            if (tokens[i].end!=missing && metadata(i)) {
                i=tokens[i].end;
                continue;
            }
            if (global(at(i))) operand(owner,i);
            if (list && i>=top) {
                destination(*list,i);
                top=next(i);
            }
        }
    }

    // Keep each label under its function, even if it has no incoming branches.
    void block(Id owner,const Item& fn,Labels& blocks,View symbol) {
        if (symbol.empty()) return;
        auto pos=positions.location(symbol);
        auto qualified=String(name(at(fn.name)))+"::"+String(symbol);
        auto node=out.node(pos,symbol,"basic_block",qualified);
        out.local_link(owner,node,pos,"contains");
        blocks.label(symbol,node);
    }

    // Prefix and prologue data can contain addresses, never instructions.
    // The optional exception personality follows both constants.
    void header_addresses(Id owner,const Item& fn) {
        Id begin=missing;
        Id i=next(fn.name+1);
        for (;i<fn.begin-1;i=next(i)) {
            if (at(i)=="personality") break;
            if (begin==missing && (at(i)=="prefix" || at(i)=="prologue")) begin=i+1;
        }
        if (begin!=missing) addresses(owner,begin,i);
    }

    // A branch in an unnamed entry block starts at the enclosing function.
    // Calls always retain their function owner, regardless of block labels.
    void body(Id owner,const Item& fn) {
        header_addresses(owner,fn);
        Labels blocks(owner);
        Id direct=missing;
        bool branch=false,list=false;
        for (Id i=fn.begin;i<fn.end;i=next(i)) {
            auto word=at(i);
            if (at(i-1)=="!") continue;
            if (at(i+1)==":" && !word.empty() && !word.starts_with('%') && !word.starts_with('@')) {
                block(owner,fn,blocks,name(word));
                branch=list=false;
                ++i;
                continue;
            }
            if (word=="call" || word=="invoke" || word=="callbr") direct=callee(i,fn.end);
            if (global(word)) operand(owner,i,i==direct);
            if (word=="switch" || word=="indirectbr" || word=="callbr" || word=="catchswitch")
                branch=list=true;
            if (word=="br" || word=="invoke" || word=="catchret" || word=="cleanupret") branch=true;
            if (branch) destination(blocks,i);
            if (tokens[i].end!=missing && !metadata(i))
                addresses(owner,i+1,tokens[i].end,list && word=="["?&blocks:nullptr);
        }
        blocks.finish(out);
    }

public:
    Llvm(const File& file,const std::vector<Token>& input,Output& output)
        :tokens(input),size(Id(input.size())),out(output),positions(file.text),
         scope("llvm:file:"+std::to_string(file.path.size())+":"+file.path+":") {}

    // Resolve visibility before emitting uses. Forward references to private
    // symbols must not bind to exports with the same spelling in other files.
    void scan() {
        for (Id i=0;i<size;) {
            if (at(i)=="define" || at(i)=="declare") i=function(i);
            else if (global(at(i)) && at(i+1)=="=") i=data(i);
            else i=next(i);
        }
        for (const auto& item:items) {
            auto symbol=name(at(item.name));
            auto owner=out.node(positions.location(symbol),symbol,item.kind);
            if (item.kind=="declaration") continue;
            auto binding=key(symbol);
            out.define(owner,"uses:"+binding);
            if (item.callable) out.define(owner,binding);
            if (item.kind=="function") body(owner,item);
            else addresses(owner,item.begin,item.end);
        }
    }
};
}
