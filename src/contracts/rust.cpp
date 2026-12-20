#include "contracts/rust.hpp"
#include "wire.hpp"
#include <algorithm>
#include <unordered_set>

namespace ct::modern {
namespace {
// Contract symbols augment the Rust graph. Never read literals (not even
// seeds or deployed addresses) or execute procedural macros.
class Contracts {
    const File& file;
    const String crate;
    const std::vector<Token>& tokens;
    const std::vector<Function>& functions;
    Facts& facts;
    Writer definitions, references, edges;
    size_t budget=16u<<20;
    bool solana=false,cosm=false,storage=false,anchorSpl=false;
    std::unordered_set<View> entrypoints;

    View at(Index i) const { return i<tokens.size()?tokens[i].text:View{}; }
    bool word(Index i) const { return !at(i).empty() && first(at(i).front()); }
    Index next(Index i) const { return i<tokens.size() && tokens[i].end!=none?tokens[i].end+1:i+1; }
    void charge(size_t amount) {
        if (amount>budget) throw Invalid{};
        budget-=amount;
    }

    // The Rust scanner emits declarations in token order. Use their
    // physical spans to distinguish same-named functions in other modules.
    auto first_function(Index token) const {
        return std::lower_bound(functions.begin(),functions.end(),token,
            [](const Function& fn,Index first){ return fn.name<first; });
    }

    // Existing function nodes keep their original ordinals and signatures.
    Id node(Index i,View kind,View label={}) {
        auto& t=tokens.at(i);
        if (label.empty()) label=t.text;
        charge(192+file.path.size()+label.size()*2);
        auto id=Id(facts.nodes.size());
        facts.nodes.push_back({file.path,t.line,t.column,String(label),String(kind),String(label),"native-rust"});
        return id;
    }

    // Only explicit local ownership or a physical operation has a direct edge.
    void link(Id from,Id to,Index i,View relation) {
        auto& name=facts.nodes[to].name;
        charge(64+name.size()+relation.size());
        edges.number(from);
        edges.number(to);
        edges.number(tokens[i].line);
        edges.number(tokens[i].column);
        edges.text(name);
        edges.text(relation);
    }

    // Cross-file names use the existing Rust crate boundary and the normal
    // dependency index, including invalidation on account-layout edits.
    void define(Id id,const String& key) {
        charge(64+key.size()*2);
        definitions.number(id);
        definitions.text(key);
        definitions.number(0);
        definitions.number(0);
        facts.provides.push_back(key);
    }

    void use(Id id,Index i,const String& key) {
        charge(64+key.size()*2+at(i).size());
        references.number(id);
        references.number(tokens[i].line);
        references.number(tokens[i].column);
        references.text(at(i));
        references.text(key);
        references.number(0);
        facts.requires_keys.push_back(key);
    }

    // Only consecutive outer attributes decorate the declaration. Skip
    // arguments of unrelated macros as a unit, including quoted fixtures.
    struct Attr {
        bool program=false,accounts=false,account=false,near=false,entry=false,privateMethod=false;
        Index seeds=none;
    };
    Index attributes(Index i,Attr& attr) const {
        while (at(i)=="#" && at(i+1)=="[") {
            Index k=i+2;
            while (word(k) && at(k+1)=="::") k+=2;
            auto name=at(k);
            attr.program|=name=="program";
            attr.account|=name=="account";
            attr.near|=name=="near" || name=="near_bindgen";
            attr.entry|=name=="entry_point";
            attr.privateMethod|=name=="private";
            if (at(k+1)=="(") {
                for (Index j=k+2;j<tokens[k+1].end;j=next(j)) {
                    if (name=="derive" && at(j)=="Accounts") attr.accounts=true;
                    if (name=="account" && at(j)=="seeds" && at(j+1)=="=") attr.seeds=j;
                    if (name=="cfg_attr" && at(j)=="entry_point" && at(j-1)==",") attr.entry=true;
                }
            }
            i=next(i+1);
        }
        if (at(i)=="pub") {
            ++i;
            if (at(i)=="(") i=next(i);
        }
        return i;
    }

    // Select a final named type after lifetimes in Context<'_, ..., T>
    // or Account<'info, T>. Stop at the enclosing type argument list.
    Index type(Index open,Index end) const {
        if (at(open)!="<") return none;
        Index result=none;
        for (Index i=open+1;i<end && i-open<64;++i) {
            if (at(i)==">" || at(i)=="<") return result;
            if (word(i)) result=i;
            else if (at(i)!="," && at(i)!="::" && !at(i).empty()) break;
        }
        return none;
    }

    // A field's type can contain commas under multiple generic brackets.
    Index field_end(Index i,Index end) const {
        unsigned depth=0;
        for (;i<end;i=next(i)) {
            if (at(i)=="<") ++depth;
            if (at(i)==">" && depth) --depth;
            if (!depth && at(i)==",") return i;
        }
        return end;
    }

    // An Anchor context declares account slots. A seeds constraint marks
    // a PDA even if the expression itself cannot be evaluated statically.
    void layout(Index name,Index block,const Attr& attrs) {
        Id owner=node(name,attrs.accounts?"accounts":attrs.near?"near-state":"account-type");
        String base=crate+(attrs.accounts?"context:":attrs.near?"near:":"account:")+String(at(name));
        define(owner,"uses:"+base);
        Index end=tokens[block].end;
        for (Index i=block+1;i<end;) {
            Attr attr;
            Index field=attributes(i,attr);
            Index stop=field_end(field,end);
            i=stop+1;
            if (!word(field) || at(field+1)!=":") continue;
            Id id=node(field,attrs.accounts?(attr.seeds==none?"account":"pda"):"storage-field");
            link(owner,id,field,"contains");
            String key=base+":"+String(at(field));
            define(id,"reads:"+key);
            define(id,"writes:"+key);
            if (!attrs.accounts) continue;
            for (Index j=field+2;j<stop;++j) {
                if (at(j)!="Account" && at(j)!="AccountLoader" && at(j)!="InterfaceAccount") continue;
                auto target=type(j+1,stop);
                if (target!=none) use(id,target,"uses:"+crate+"account:"+String(at(target)));
                break;
            }
            if (attr.seeds!=none && at(attr.seeds+2)=="[") {
                for (Index j=attr.seeds+3;j<tokens[attr.seeds+2].end;++j) {
                    if (word(j) && at(j+1)=="." && at(j+2)=="key")
                        use(id,j,"reads:"+base+":"+String(at(j)));
                }
            }
        }
    }

    // Separate reads from assignments and read-modify-write operations,
    // even for a field chain such as ctx.accounts.vault.balance += amount.
    void access(Id caller,Index field,const String& key) {
        Index op=field+1;
        while (at(op)=="." && word(op+1) && op-field<48) op+=2;
        auto s=at(op);
        if (s!="=") use(caller,field,"reads:"+key);
        if (s=="=" || ((s=="+" || s=="-" || s=="*" || s=="/") && at(op+1)=="="))
            use(caller,field,"writes:"+key);
    }

    // A CPI operation represents the observed invocation, not the
    // implementation at a guessed address. Only explicit paths or
    // construction of a CpiContext identify a high-level CPI.
    void solana_body(Id id,const Function& fn,View parameter,View context) {
        std::unordered_set<View> cpi;
        for (Index i=fn.begin;i<fn.end;++i) {
            if (at(i)=="!" && i+1<fn.end && tokens[i+1].end!=none) { i=tokens[i+1].end; continue; }
            if (!parameter.empty() && at(i)==parameter && at(i+1)=="." &&
                at(i+2)=="accounts" && at(i+3)=="." && word(i+4) && at(i+5)!="(")
                access(id,i+4,crate+"context:"+String(context)+":"+String(at(i+4)));
            if (context.empty() && at(i)=="let" && word(i+1) && at(i+2)=="=" &&
                at(i+3)=="next_account_info" && at(i+4)=="(")
                link(id,node(i+1,"account"),i+1,"uses");
            if (at(i)=="let" && word(i+1) && at(i+2)=="=" && at(i+3)=="CpiContext")
                cpi.insert(at(i+1));
            if (!word(i) || at(i+1)!="(") continue;
            bool qualified=at(i-1)=="::";
            bool address=qualified && at(i-2)=="Pubkey" &&
                (at(i)=="find_program_address" || at(i)=="create_program_address" || at(i)=="try_find_program_address");
            bool converted=anchorSpl && qualified && (at(i-2)=="token_interface" || at(i-2)=="token") &&
                at(i+2)==parameter && at(i+3)=="." && at(i+4)=="accounts" && at(i+5)=="." &&
                at(i+6).starts_with("into") && at(i+7)=="(";
            bool direct=(at(i)=="invoke" || at(i)=="invoke_signed") && at(i-1)!="." &&
                (!qualified || at(i-2)=="program" || at(i-2)=="solana_cpi");
            bool invoke=converted || direct || (qualified && at(i-2)=="cpi") ||
                (qualified && (at(i+2)=="CpiContext" || cpi.contains(at(i+2))));
            if (!address && !invoke) continue;
            String label;
            if (qualified && word(i-2)) {
                if (at(i-2)=="cpi" && at(i-3)=="::" && word(i-4)) label=String(at(i-4))+"::";
                label+=String(at(i-2))+"::";
            }
            label+=at(i);
            Id operation=node(i,address?"pda-derivation":"cpi",label);
            link(id,operation,i,address?"derives":"invokes");
        }
    }

    // Only public functions with a Context parameter in a program module
    // are instructions. Keep helper functions as ordinary Rust methods.
    void program(Index name,Index block) {
        Id owner=node(name,"anchor-program");
        auto it=first_function(block);
        for (;it!=functions.end() && it->name<tokens[block].end;++it) {
            const auto& fn=*it;
            if (at(fn.name-2)!="pub" || at(fn.name-1)!="fn") continue;
            Index arg=fn.open+1;
            if (at(arg)=="mut") ++arg;
            if (!word(arg) || at(arg+1)!=":" || at(arg+2)!="Context") continue;
            auto target=type(arg+3,tokens[fn.open].end);
            if (target==none) continue;
            auto id=Id(it-functions.begin());
            facts.nodes[id].kind="anchor-instruction";
            link(owner,id,fn.name,"contains");
            use(id,target,"uses:"+crate+"context:"+String(at(target)));
            solana_body(id,fn,at(arg),at(target));
        }
    }

    // A public method in a decorated impl is an SDK endpoint. A private
    // callback has a separate kind and is not advertised as a public method.
    void near(Index owner,Index block) {
        auto it=first_function(block);
        Index start=block+1;
        for (;it!=functions.end() && it->name<tokens[block].end;++it) {
            Attr attr;
            attributes(start,attr);
            start=it->end+1;
            auto id=Id(it-functions.begin());
            if (at(it->name-2)!="pub") continue;
            facts.nodes[id].kind=attr.privateMethod?"near-callback":"near-method";
            String key=crate+"near:"+String(at(owner));
            use(id,owner,"uses:"+key);
            for (Index i=it->begin;i<it->end;++i) {
                if (at(i)=="!" && i+1<it->end && tokens[i+1].end!=none) { i=tokens[i+1].end; continue; }
                if (at(i)=="self" && at(i+1)=="." && word(i+2) && at(i+3)!="(") {
                    auto slot=key+":"+String(at(i+2));
                    if (at(i+3)=="." && at(i+5)=="(" && (at(i+4)=="insert" || at(i+4)=="remove" ||
                        at(i+4)=="push" || at(i+4)=="clear")) use(id,i+2,"writes:"+slot);
                    else access(id,i+2,slot);
                }
                if (at(i)=="ext" && at(i-1)=="::" && word(i-2) && at(i+1)=="(") {
                    auto j=next(i+1);
                    for (unsigned count=0;count<8 && at(j)=="." && word(j+1) && at(j+2)=="(";++count) {
                        if (!at(j+1).starts_with("with_")) {
                            String label=String(at(i-2))+"::"+String(at(j+1));
                            link(id,node(j+1,"near-call",label),j+1,"invokes");
                            break;
                        }
                        j=next(j+2);
                    }
                }
            }
        }
    }

    // Item and Map keys are opaque. Use the Rust symbol instead, and
    // distinguish update (read plus write) from save and load.
    void wasm(Id id,bool entryPoint) {
        auto& fn=functions[id];
        if (entryPoint) facts.nodes[id].kind="cosmwasm-entry-point";
        for (Index i=fn.begin;i<fn.end;++i) {
            if (at(i)=="!" && i+1<fn.end && tokens[i+1].end!=none) { i=tokens[i+1].end; continue; }
            if (word(i) && at(i+1)=="." && at(i+3)=="(" && at(i).front()>='A' && at(i).front()<='Z') {
                auto op=at(i+2);
                auto key=crate+"wasm:"+String(at(i));
                if (op=="load" || op=="may_load" || op=="has" || op=="update") use(id,i,"reads:"+key);
                if (op=="save" || op=="remove" || op=="update") use(id,i,"writes:"+key);
            }
            if (at(i)=="WasmMsg" && at(i+1)=="::" && word(i+2) && at(i+3)=="{")
                link(id,node(i+2,"wasm-message",String("WasmMsg::")+String(at(i+2))),i+2,"invokes");
        }
    }

    // Read provenance from top-level imports, not bare names inside
    // functions, strings or test macros.
    void imports() {
        for (Index i=0;i<tokens.size();i=next(i)) {
            if (at(i)=="use") {
                auto name=at(i+1);
                solana|=name=="solana_program" || name=="solana_program_entrypoint";
                cosm|=name=="cosmwasm_std";
                anchorSpl|=name=="anchor_spl";
                storage|=name=="cw_storage_plus";
            }
            if (at(i)=="entrypoint" && at(i+1)=="!" && at(i+2)=="(" && word(i+3) && at(i+4)==")")
                entrypoints.insert(at(i+3));
        }
    }

    // Associate an annotated entry point with its existing function by
    // physical token index. Never fall back to another same-named function.
    void entry(Index name,bool entryPoint) {
        auto it=first_function(name);
        if (it==functions.end() || it->name!=name) return;
        if (cosm) wasm(Id(it-functions.begin()),entryPoint);
        if (solana && entrypoints.contains(at(name))) {
            Id id=Id(it-functions.begin());
            facts.nodes[id].kind="solana-entrypoint";
            solana_body(id,*it,{},{});
        }
    }

public:
    Contracts(const File& file,View crate,const std::vector<Token>& tokens,
              const std::vector<Function>& functions,Facts& facts):
        file(file),crate(crate),tokens(tokens),functions(functions),facts(facts) {}

    // Append complete contract facts after native Rust emission.
    void run() {
        imports();
        for (Index i=0;i<tokens.size();) {
            Attr attr;
            i=attributes(i,attr);
            Index name=i+1;
            if ((solana || cosm) && at(i)=="fn" && word(name)) entry(name,attr.entry);
            if (storage && at(i)=="const" && word(name) && at(name+1)==":" &&
                (at(name+2)=="Map" || at(name+2)=="Item") && at(name+3)=="<") {
                auto id=node(name,"cosmwasm-storage");
                auto key=crate+"wasm:"+String(at(name));
                define(id,"reads:"+key);
                define(id,"writes:"+key);
            }
            bool structure=at(i)=="struct" && (attr.near || attr.account || attr.accounts);
            if (word(name) && (structure || (attr.program && at(i)=="mod") || (attr.near && at(i)=="impl"))) {
                Index j=name+1;
                while (j<tokens.size() && j-name<96 && at(j)!="{" && at(j)!=";") j=next(j);
                if (at(j)=="{") {
                    if (structure) layout(name,j,attr);
                    else if (attr.program) program(name,j);
                    else near(name,j);
                    i=next(j);
                    continue;
                }
            }
            i=next(i);
        }
        facts.declarations+=definitions.data;
        facts.references+=references.data;
        facts.hardware+=edges.data;
    }
};
}

void rust_contracts(const File& file,View crate,const std::vector<Token>& tokens,
                    const std::vector<Function>& functions,Facts& facts) {
    // Plain Rust files without attributes or SDK tokens need no second pass.
    if (file.text.find('#')==View::npos && file.text.find("entrypoint")==View::npos &&
        file.text.find("cosmwasm_std")==View::npos && file.text.find("cw_storage_plus")==View::npos) return;
    Contracts(file,crate,tokens,functions,facts).run();
}
}
