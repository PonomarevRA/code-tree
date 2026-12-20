#include "contracts/chain_tokens.hpp"
#include "document_scope.hpp"

namespace ct::documents {
namespace {
using namespace chains;

class Ton : public Tokens {
protected:
    const File& file;
    Output& out;
    Scope scope;
    Id root;

    Ton(const File& source,Output& output,View text):
        Tokens(text),file(source),out(output),scope(out,file.path),root(page(out,file,"source-unit")) {}

    // A path is relative to the submitted file. No filesystem reads, implicit
    // global lookups or transitive imports are needed for binding.
    void include(size_t i,View suffix) {
        auto name=path(i);
        if (name.empty() || name.front()=='@') return;
        auto dest=relative_file(file.path,name,suffix);
        if (dest.empty()) return;
        scope.add(dest);
        out.use(root,pos(i),name,"includes:doc:"+dest);
    }

    Id child(Id owner,size_t token,View kind,View signature={}) {
        auto id=out.node(pos(token),at(token),kind,signature);
        out.local_link(owner,id,pos(token),"contains");
        return id;
    }
};

class Tact : public Ton {
    // Only a typed constructor serialized in a message body establishes a
    // send. The target address may be dynamic, even for a known message.
    bool typed_send(Id from,size_t open) {
        size_t arg=open+1;
        if (!word(arg) || at(arg+1)!="{") return false;
        auto end=next(arg+1);
        if (at(end)==",") ++end;
        if (end!=next(open)-1) return false;
        for (size_t i=arg+2;i<next(arg+1)-1;i=next(i)) {
            if (at(i)!="body" || at(i+1)!=":" || !word(i+2) || at(i+3)!="{") continue;
            auto tail=next(i+3);
            if (at(tail)=="." && at(tail+1)=="toCell" && at(tail+2)=="(" && at(tail+3)==")" &&
                (at(tail+4)=="," || at(tail+4)=="}")) {
                scope.use(from,pos(i+2),at(i+2),"tact-message","sends");
                return true;
            }
        }
        return false;
    }

    // Scope state and helper lookups to a single contract, even when a
    // file declares several contracts with identically named members.
    void bind(const Body& b,const Names& fields,const Names& methods) {
        for (size_t i=b.start;i<b.end;++i) {
            if (!word(i)) continue;
            auto name=at(i);
            if (at(i-1)==".") {
                if (at(i-2)!="self") continue;
                if (at(i+1)=="(") {
                    auto id=methods.find(name);
                    if (id!=missing) out.local_link(b.id,id,pos(i),"calls");
                } else {
                    auto field=fields.find(name);
                    if (field==missing) continue;
                    bool plain=at(i+1)=="=" && at(i+2)!="=";
                    bool update=at(i+2)=="=" && at(i+1).size()==1 &&
                        View("+-*/%&|^").find(at(i+1))!=View::npos;
                    if (!plain) out.local_link(b.id,field,pos(i),"reads");
                    if (plain || update) out.local_link(b.id,field,pos(i),"writes");
                }
            } else if (name=="initOf" && word(i+1) && at(i+2)=="(") {
                scope.use(b.id,pos(i+1),at(i+1),"tact-contract","instantiates");
            } else if ((name=="send" || name=="message" || name=="deploy") && at(i+1)=="(") {
                // A cell or text payload has a send site but no proven schema.
                if (!typed_send(b.id,i+1)) {
                    auto site=out.node(pos(i),name,"message-send");
                    out.local_link(b.id,site,pos(i),"sends");
                }
            } else if (name=="emit" && at(i+1)=="(") {
                auto site=out.node(pos(i),name,"message-emit");
                out.local_link(b.id,site,pos(i),"emits");
            }
        }
    }

    // Skip parameterless, text and catch-all receivers when resolving
    // message types. A text comment must not become a symbol.
    void receiver(Id id,size_t open) {
        if (!word(open+1) || at(open+2)!=":") return;
        size_t name=open+3;
        if (at(name)=="bounced" && at(name+1)=="<") name+=2;
        if (word(name) && at(name)!="Slice" && at(name)!="String")
            scope.use(id,pos(name),at(name),"tact-message","receives");
    }

    void contract(Id owner,size_t start,size_t end) {
        Names fields,methods;
        std::vector<Body> bodies;
        for (size_t i=start;i<end;) {
            auto kind=at(i);
            bool recv=kind=="receive" || kind=="external" || kind=="bounced";
            if (word(i) && at(i+1)==":") {
                fields.add(kind,child(owner,i,"storage-field"));
                while (i<end && at(i)!=";") i=next(i);
                if (i==end) throw Invalid{};
                ++i;
                continue;
            }
            if (!recv && kind!="init" && kind!="fun") {
                i=next(i);
                continue;
            }
            size_t name=i+(kind=="fun");
            if (!word(name) || at(name+1)!="(") throw Invalid{};
            auto open=boundary(next(name+1),end);
            if (open==end) throw Invalid{};
            if (at(open)=="{") {
                auto id=child(owner,name,recv?"receiver":kind=="init"?"constructor":"function");
                if (recv) receiver(id,name+1);
                else if (kind=="fun") methods.add(at(name),id);
                bodies.push_back({id,open+1,next(open)-1});
            }
            i=next(open);
        }
        for (const auto& body:bodies) bind(body,fields,methods);
    }

public:
    Tact(const File& source,Output& output):Ton(source,output,source.text) {}

    // Register message schemas and contract types independently so a shared
    // schema never selects a concrete destination by name alone.
    void scan() {
        for (size_t i=0;i<size();) {
            auto kind=at(i);
            if (kind=="import") include(i+1,".tact");
            if (kind!="message" && kind!="contract" && kind!="trait") {
                i=next(i);
                continue;
            }
            size_t name=i+1;
            if (kind=="message" && at(name)=="(") name=next(name);
            if (!word(name)) throw Invalid{};
            auto open=boundary(name+1,size());
            if (at(open)!="{") throw Invalid{};
            auto id=child(root,name,kind);
            if (kind=="message") scope.define(id,"tact-message",at(name));
            else {
                if (kind=="contract") scope.define(id,"tact-contract",at(name));
                contract(id,open+1,next(open)-1);
            }
            i=next(open);
        }
        scope.finish();
    }
};

// FunC comments are not C-style. Preserve line and UTF-16 column numbers
// while replacing nested block comments and ;; lines outside quoted text.
String func_source(View source) {
    String text;
    text.reserve(source.size());
    bool quote=false,line=false;
    size_t depth=0;
    while (!source.empty()) {
        unsigned char c=source.front();
        if (c=='\r' || c=='\n') {
            text+=char(c);
            line=false;
        } else if (quote) {
            if (c=='\\' && source.size()>1) {
                text+='\\';
                source.remove_prefix(1);
            } else if (c=='"') quote=false;
            text+=source.front();
        } else if (!line && source.starts_with("{-")) {
            ++depth;
            text+="  ";
            source.remove_prefix(1);
        } else if (depth && source.starts_with("-}")) {
            --depth;
            text+="  ";
            source.remove_prefix(1);
        } else if (line || depth || source.starts_with(";;")) {
            if (!depth) line=true;
            if ((c&192)!=128) text.append(c>=240?2:1,' ');
        } else {
            if (c=='"') quote=true;
            text+=char(c);
        }
        source.remove_prefix(1);
    }
    if (depth || quote) throw Invalid{};
    return text;
}

class Func : public Ton {
    // A message opcode can be defined in a separate included header. Only
    // explicit comparisons and 32-bit serialized tags establish its role.
    void bind(const Body& body) {
        for (size_t i=body.start;i<body.end;++i) {
            if (!word(i)) continue;
            if (at(i)=="op" && at(i+1)=="::" && word(i+2)) {
                bool comparison=at(i-1)=="=" && at(i-2)=="=" && at(i-3)=="op";
                bool stored=at(i-1)=="(" && at(i-2)=="store_uint" && at(i+3)=="," && at(i+4)=="32";
                scope.use(body.id,pos(i+2),at(i+2),"func-op",comparison?"receives":stored?"uses":"uses?");
            }
            if (at(i+1)!="(" || at(i-1)=="::" || at(i-1)=="." || at(i-1)=="~") continue;
            if (at(i)=="send_raw_message") {
                auto site=out.node(pos(i),at(i),"message-send");
                out.local_link(body.id,site,pos(i),"sends");
            } else if (at(i)!="if" && at(i)!="while" && at(i)!="return") {
                scope.use(body.id,pos(i),at(i),"func-fn","calls?");
            }
        }
    }
public:
    Func(const File& f,Output& output,View text):Ton(f,output,text) {}

    // Parse top-level definitions only. Prototypes and asm imports don't
    // create duplicate targets for the same implementation.
    void scan() {
        for (size_t i=0;i<size();) {
            auto name=at(i);
            if (name=="include" && at(i-1)=="#") include(i+1,{});
            if (name=="op" && at(i+1)=="::" && word(i+2) && at(i+3)=="=") {
                auto id=child(root,i+2,"message-opcode");
                scope.define(id,"func-op",at(i+2));
            }
            if (word(i) && at(i+1)=="(") {
                auto j=next(i+1);
                while (at(j)=="impure" || at(j)=="inline" || at(j)=="inline_ref" || at(j)=="method_id") {
                    if (at(j++)=="method_id" && at(j)=="(") j=next(j);
                }
                if (at(j)=="{") {
                    bool recv=name=="recv_internal" || name=="recv_external";
                    auto id=child(root,i,recv?"receiver":"function");
                    scope.define(id,"func-fn",name);
                    bind({id,j+1,next(j)-1});
                    i=next(j);
                    continue;
                }
            }
            i=next(i);
        }
        scope.finish();
    }
};
}

void ton(const File& file,Output& out,View provider) {
    try {
        if (provider=="native-tact") Tact(file,out).scan();
        else {
            auto text=func_source(file.text);
            Func(file,out,text).scan();
        }
    } catch (const extra::Invalid&) { throw Invalid{}; }
}
}
