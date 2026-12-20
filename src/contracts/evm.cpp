#include "documents.hpp"
#include "source_locations.hpp"
#include "json.hpp"

namespace ct::documents {
namespace {
using solc::Value;
using Methods=std::unordered_map<String,Id>;

// Normalize only hexadecimal values. No external selector directory is used.
unsigned digit(char c) {
    if (c>='0' && c<='9') return c-'0';
    if (c>='a' && c<='f') return c-'a'+10;
    if (c>='A' && c<='F') return c-'A'+10;
    throw Invalid{};
}

String hex(View value) {
    String result="0x";
    for (char c:value) result+="0123456789abcdef"[digit(c)];
    return result;
}

View unprefixed(View value) {
    if (value.starts_with("0x") || value.starts_with("0X")) value.remove_prefix(2);
    return value;
}

// Reject arbitrary values in ABI identifiers and array dimensions before
// copying them into symbols. Empty parameter names are legal.
bool identifier(View text) {
    if (text.empty() || text.size()>1024 || (text.front()>='0' && text.front()<='9')) return false;
    for (auto c:text) if ((!word(c) && c!='$') || c=='-') return false;
    return true;
}

void dimensions(View dims) {
    while (!dims.empty()) {
        if (dims.front()!='[') throw Invalid{};
        dims.remove_prefix(1);
        while (!dims.empty() && dims.front()>='0' && dims.front()<='9') dims.remove_prefix(1);
        if (dims.empty() || dims.front()!=']') throw Invalid{};
        dims.remove_prefix(1);
    }
}

// Restrict elementary names to ABI forms. Source-level type names belong
// to internalType and must not masquerade as canonical method signatures.
bool elementary(View type) {
    if (type=="address" || type=="bool" || type=="string" || type=="function" ||
        type=="bytes" || type=="uint" || type=="int" || type=="fixed" || type=="ufixed") return true;
    auto size=[](View n,unsigned max) {
        if (n.empty() || n.front()=='0') return 0u;
        unsigned value=0;
        auto result=std::from_chars(n.data(),n.data()+n.size(),value);
        if (result.ec!=std::errc{} || result.ptr!=n.data()+n.size() || value>max) return 0u;
        return value;
    };
    if (type.starts_with("bytes")) return size(type.substr(5),32)>0;
    if (type.starts_with("u")) type.remove_prefix(1);
    if (type.starts_with("fixed")) {
        auto x=type.find('x',5);
        if (x==View::npos || !size(type.substr(x+1),80)) return false;
        type=type.substr(5,x-5);
    } else if (type.starts_with("int")) type.remove_prefix(3);
    else return false;
    auto bits=size(type,256);
    return bits && bits%8==0;
}

// Canonical tuple components are part of overload identity. Parameter names,
// indexed flags, return types and compiler-specific internalType are not.
void abi_type(const Value& param,String& result,unsigned depth=0) {
    auto type=param.str("type");
    if (type.empty() || type.size()>1024 || depth>32 || result.size()>4096) throw Invalid{};
    auto base=type.substr(0,type.find('['));
    auto dims=type.substr(base.size());
    dimensions(dims);
    auto& components=param["components"];
    if (base=="tuple") {
        if (components.kind!='[') throw Invalid{};
        result+='(';
        for (auto& item:components.items) {
            if (&item!=&components.items.front()) result+=',';
            abi_type(item,result,depth+1);
        }
        result+=')';
    } else {
        if (components.kind || !elementary(base)) throw Invalid{};
        result+=base;
        if (base=="uint" || base=="int") result+="256";
        if (base=="fixed" || base=="ufixed") result+="128x18";
    }
    result+=dims;
    if (result.size()>4096) throw Invalid{};
}

class Interface {
    const solc::Document& document;
    View text;
    const Locations& positions;
    Output& out;
    Methods functions;

    Pos position(View token) const {
        return positions(text.substr(document.offset(token),1));
    }

    // Parameters have their own source positions, including unnamed results.
    void params(const Value& array,Id owner,bool output) {
        if (array.kind && array.kind!='[') throw Invalid{};
        for (auto& item:array.items) {
            String type;
            abi_type(item,type);
            auto name=item.str("name");
            if ((item["name"].kind && item["name"].kind!='"') ||
                (!name.empty() && !identifier(name))) throw Invalid{};
            auto pos=position(name.empty()?item.str("type"):name);
            View kind=output?"abi-output":item["indexed"].text=="true"?"abi-indexed":"abi-input";
            auto id=out.node(pos,name.empty()?View(type):name,kind,type);
            out.local_link(owner,id,pos,"contains");
        }
    }

    // Use only the supplied method map. Selector collisions and duplicate
    // declarations must never silently select one ABI overload.
    Methods selectors(const Value& map) const {
        Methods result;
        if (map.kind && map.kind!='{') throw Invalid{};
        for (auto& entry:map.items) {
            auto value=unprefixed(entry.text);
            if (entry.kind!='"' || value.size()!=8) throw Invalid{};
            auto fn=functions.find(String(entry.key));
            auto [it,unique]=result.emplace(hex(value),fn==functions.end()?missing:fn->second);
            if (!unique) it->second=missing;
        }
        return result;
    }

public:
    Interface(const solc::Document& doc,View input,const Locations& loc,Output& output)
        :document(doc),text(input),positions(loc),out(output) {}

    // Distinct overloads share a display name but keep separate signatures.
    Methods scan(Id owner,const Value& abi,const Value& map) {
        if (abi.kind!='[') throw Invalid{};
        for (auto& item:abi.items) {
            View kind=item.str("type");
            bool named=kind=="event" || kind=="error" || kind=="function";
            if (!named && kind!="constructor" && kind!="receive" && kind!="fallback") throw Invalid{};
            auto name=named?item.str("name"):kind;
            if (!identifier(name)) throw Invalid{};
            auto pos=position(name);
            String signature=String(name)+"(";
            auto& inputs=item["inputs"];
            for (auto& param:inputs.items) {
                if (&param!=&inputs.items.front()) signature+=',';
                abi_type(param,signature);
            }
            signature+=')';
            auto id=out.node(pos,name,kind,signature);
            out.local_link(owner,id,pos,"contains");
            params(inputs,id,false);
            params(item["outputs"],id,true);
            if (kind=="function") {
                auto [it,unique]=functions.emplace(std::move(signature),id);
                if (!unique) it->second=missing;
            }
        }
        return selectors(map);
    }
};

// Keep bytecode as a view of the input. Jump destinations are marked only at
// decoded instruction boundaries, never inside PUSH data.
class Runtime {
    View code;
    const Locations& positions;
    Output& out;
    const Methods& methods;
    std::vector<bool> destinations;

    unsigned byte(size_t pc) const { return digit(code[pc*2])*16+digit(code[pc*2+1]); }
    Pos location(size_t pc) const { return positions(code.substr(pc*2,2)); }
    static unsigned width(unsigned op) { return op>=0x60 && op<=0x7f ? op-0x5f : 0; }

    // A Solidity CBOR trailer follows INVALID and ends in its big-endian
    // length. Skip recognizable metadata so digest bytes cannot become calls.
    void decode() {
        if (code.empty() || code.size()%2) throw Invalid{};
        for (char c:code) digit(c);
        size_t size=code.size()/2;
        if (size>=4) {
            auto len=byte(size-2)*256+byte(size-1);
            if (len>=6 && len+2<size) {
                auto start=size-len-2;
                auto tag=hex(code.substr(start*2+2,10));
                if (byte(start-1)==0xfe && (byte(start)&0xe0)==0xa0 &&
                    (tag=="0x6469706673" || tag=="0x64736f6c63" || tag=="0x65627a7a72"))
                    size=start;
            }
        }
        destinations.resize(size);
        for (size_t pc=0;pc<size;) {
            auto op=byte(pc);
            destinations[pc]=op==0x5b;
            pc+=width(op)+1;
            if (pc>size) throw Invalid{};
        }
    }

    // Accept the direct equality dispatcher only. Standalone constants,
    // range comparisons and jump targets in immediate data are excluded.
    void selector(Id owner,size_t pc) {
        if (pc+8>=destinations.size() || byte(pc+5)!=0x14) return;
        auto bytes=width(byte(pc+6));
        if (!bytes || bytes>4 || pc+7+bytes>=destinations.size() || byte(pc+7+bytes)!=0x57) return;
        size_t target=0;
        for (size_t i=0;i<bytes;++i) target=target*256+byte(pc+7+i);
        if (target>=destinations.size() || !destinations[target]) return;
        auto name=hex(code.substr((pc+1)*2,8));
        auto pos=location(pc+1);
        auto id=out.node(pos,name,"evm-selector");
        out.local_link(owner,id,pos,"contains");
        auto it=methods.find(name);
        if (it!=methods.end() && it->second!=missing) out.local_link(id,it->second,pos,"implements");
    }

    // A constant destination is justified only when the last two instructions
    // supply the address and gas in order. Other calls retain an opcode site.
    void call(Id owner,size_t pc,unsigned op,size_t address,size_t gas) {
        auto pos=location(pc);
        View name=op==0xf4?"DELEGATECALL":op==0xfa?"STATICCALL":op==0xf2?"CALLCODE":"CALL";
        auto id=out.node(pos,name,"evm-call",String(name)+"@"+std::to_string(pc));
        out.local_link(owner,id,pos,"contains");
        if (pc<22 || byte(address)!=0x73 || (byte(gas)!=0x5a && !width(byte(gas)))) return;
        auto target=hex(code.substr((address+1)*2,40));
        auto dest=out.node(location(address+1),target,"evm-address");
        View relation=op==0xf4?"delegates_to":op==0xfa?"staticcalls":"calls";
        out.local_link(id,dest,pos,relation);
    }

public:
    Runtime(View input,const Locations& loc,Output& output,const Methods& ids)
        :code(unprefixed(trim(input))),positions(loc),out(output),methods(ids) {}

    // Match only the full ERC-1167 runtime. Its literal address starts at byte 10.
    void scan(Id parent,View path) {
        decode();
        bool clone=code.size()==90 && hex(code.substr(0,20))=="0x363d3d373d3d3d363d73" &&
                   hex(code.substr(60))=="0x5af43d82803e903d91602b57fd5bf3";
        auto owner=out.node({1,UINT32_MAX-1},path,clone?"erc1167-proxy":"evm-runtime");
        if (parent!=missing) out.local_link(parent,owner,location(0),"contains");
        size_t address=0,gas=0;
        for (size_t pc=0;pc<destinations.size();) {
            auto op=byte(pc);
            if (op==0x63) selector(owner,pc);
            if (op==0xf1 || op==0xf2 || op==0xf4 || op==0xfa) call(owner,pc,op,address,gas);
            address=gas;
            gas=pc;
            pc+=1+width(op);
        }
    }
};
}

// Accept a bare ABI or a single artifact. Creation code is deliberately
// ignored. Only deployedBytecode is a runtime artifact.
void evm(const File& file,Output& out,View provider) {
    Locations positions(file.text);
    if (provider=="native-evm-bytecode") {
        Runtime(file.text,positions,out,{}).scan(missing,file.path);
        return;
    }
    try {
        solc::Document document(file);
        auto& root=document.root;
        auto& abi=root.kind=='['?root:root["abi"];
        auto& evm=root["evm"].kind?root["evm"]:root;
        auto owner=out.node({1,UINT32_MAX-2},file.path,"evm-abi");
        auto methods=Interface(document,file.text,positions,out).scan(owner,abi,evm["methodIdentifiers"]);
        auto& runtime=evm["deployedBytecode"];
        if (runtime.kind && runtime.kind!='"' && runtime["object"].kind!='"') throw Invalid{};
        auto code=runtime.kind=='"'?runtime.text:runtime.str("object");
        if (code.empty() || code=="0x") return;
        auto source=View(file.text).substr(document.offset(code),code.size());
        if (source!=code) throw Invalid{};
        Runtime(source,positions,out,methods).scan(owner,file.path);
    } catch (const std::invalid_argument&) { throw Invalid{}; }
}
}
