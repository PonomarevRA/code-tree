#include "embedded.hpp"
#include "python_lexer.hpp"
#include <algorithm>

namespace ct::embedded {
namespace {
using Line=py::Tokens;
using Token=py::Token;
struct Binding {
    Text family{},type{};
    Id device=module;
};
struct Scope {
    Id indent,owner;
    std::unordered_map<Text,Binding> names;
};

Text at(Line line,size_t i) { return i<line.size()?line[i].text:Text{}; }
Point point(const Token& t) { return {t.line,t.column}; }

// Select one simple positional or keyword argument. Skip nested expressions
// and ignore strings except the documented Pico board alias.
const Token* argument(Line line,size_t open,Text keyword,size_t position=0) {
    auto depth=line[open].depth;
    size_t start=open+1,slot=0;
    for (size_t i=start;i<line.size() && i-open<256;++i) {
        auto& t=line[i];
        bool close=t.text==")" && t.depth==depth;
        if (!close && !(t.depth==depth+1 && t.text==",")) continue;
        bool named=start+1<i && line[start+1].text=="=";
        if (named && line[start].text==keyword && i==start+3) return &line[start+2];
        if (!named && slot==position && i==start+1) return &line[start];
        if (close) break;
        ++slot;
        start=i+1;
    }
    return nullptr;
}

// Map only imported constructors with a known kind of first operand.
Text resource_kind(Binding symbol) {
    auto type=symbol.type;
    if (symbol.family=="machine") {
        if (type=="Pin") return "pin";
        if (type=="ADC") return "adc-channel";
        if (type=="I2C" || type=="SPI" || type=="UART") return type;
    }
    if (symbol.family=="gpiozero" && (type=="LED" || type=="Button" || type=="PWMLED" ||
        type=="Buzzer" || type=="DigitalInputDevice" || type=="DigitalOutputDevice")) return "pin";
    return {};
}

// All bindings borrow identifiers from the current file. Unknown assignments
// shadow prior devices instead of guessing their runtime value.
class Devices {
    Evidence out;
    std::vector<Scope> scopes{{0,module,{}}};
    std::unordered_map<uint64_t,Id> definitions;
    Id owner() const { return scopes.back().owner; }
    static uint64_t key(Id line,Id column) { return (uint64_t(line)<<32)|column; }

    Binding lookup(Text name) const {
        for (auto scope=scopes.rbegin();scope!=scopes.rend();++scope) {
            auto it=scope->names.find(name);
            if (it!=scope->names.end()) return it->second;
        }
        return {};
    }

    // Require an actual import and respect aliases for modules and symbols.
    bool imports(Line line) {
        bool from=at(line,0)=="from";
        if (!from && at(line,0)!="import") return false;
        auto family=at(line,1);
        size_t i=2;
        if (family=="RPi" && at(line,i)=="." && at(line,i+1)=="GPIO") {
            family="RPi.GPIO";
            i+=2;
        }
        bool known=family=="machine" || family=="gpiozero" || family=="RPi.GPIO" || family=="RPi";
        auto& names=scopes.back().names;
        if (!from) {
            Text name=at(line,i)=="as"?at(line,i+1):at(line,1);
            if (name=="RPi") family="RPi";
            names[name]=known?Binding{family}:Binding{};
            return true;
        }
        if (at(line,i++)!="import") return true;
        for (;i<line.size();++i) {
            if (!line[i].word) continue;
            auto item=line[i].text,name=item;
            if (at(line,i+1)=="as") {
                name=at(line,i+2);
                i+=2;
            }
            if (family=="RPi" && item=="GPIO") names[name]={"RPi.GPIO"};
            else names[name]=known?Binding{family,item}:Binding{};
        }
        return true;
    }

    // Track named callbacks on interrupt APIs and GPIO Zero event properties.
    void callback(Line line,size_t i,Text api,Text keyword,size_t slot) {
        auto cb=argument(line,i+1,keyword,slot);
        if (cb && cb->word) out.callback(owner(),point(line[i]),api,cb->text);
    }

    // Keep RPi.GPIO channel numbering in the spelling used by this file.
    void gpio(Line line,size_t i,Text method) {
        Text relation;
        if (method=="setup") relation="configures";
        else if (method=="input") relation="reads";
        else if (method=="output") relation="writes";
        else if (method=="add_event_detect") {
            relation="watches";
            callback(line,i,method,"callback",2);
        } else return;
        auto pin=argument(line,i+1,"channel");
        if (!pin) return;
        auto target=out.resource(point(*pin),"RPi.GPIO","pin",pin->text);
        out.link(owner(),target,point(line[i]),method,relation);
    }

    // GPIO Zero supports assigning a bound method or wiring an input as
    // a value source. Preserve direction without manufacturing a function.
    void route(Line line,size_t i,Id device) {
        if (at(line,i+1)!="=" || i+2>=line.size() || !line[i+2].word) return;
        auto name=line[i].text;
        auto target=lookup(line[i+2].text);
        auto site=point(line[i]);
        if (name=="source") {
            if (i+3==line.size() && target.device!=module)
                out.link(target.device,device,site,name,"feeds");
            return;
        }
        if (i+3==line.size() && target.device==module && line[i+2].text!="None")
            out.callback(owner(),site,name,line[i+2].text);
        else if (i+5==line.size() && at(line,i+3)=="." && target.device!=module) {
            auto method=line[i+4].text;
            if (method!="on" && method!="off" && method!="toggle" && method!="blink") return;
            out.link(device,target.device,site,method,"triggers");
        } else return;
        out.link(owner(),device,site,name,"watches");
    }

    // A method or property must have an observed device as its receiver.
    void access(Line line,size_t i,Id device) {
        Text name=at(line,i),next=at(line,i+1),relation;
        if (name=="source" || name=="when_pressed" || name=="when_released" || name=="when_held")
            return route(line,i,device);
        if (name=="irq" && next=="(") {
            callback(line,i,name,"handler",0);
            relation="watches";
        } else if ((name=="duty_u16" || name=="duty_ns" || name=="freq") && next=="(") {
            if (at(line,i+2)==")") relation="reads";
            else relation=name=="freq"?"configures":"writes";
        } else if (name=="value") {
            bool writes=next=="=" || (next=="(" && at(line,i+2)!=")");
            relation=writes?"writes":"reads";
        } else if (name=="is_pressed" || name=="is_active") relation="reads";
        else if (next!="(") return;
        else if (name=="on" || name=="off" || name=="toggle" || name=="blink" ||
                 name=="write" || name=="writeto" || name=="high" || name=="low" ||
                 name=="out" || name=="writeto_mem") relation="writes";
        else if (name=="read" || name=="read_u16" || name=="readfrom" || name=="readinto" ||
                 name=="readfrom_mem" || name=="readline") relation="reads";
        else if (name=="init") relation="configures";
        else return;
        out.link(owner(),device,point(line[i]),name,relation);
    }

    // Connect PWM to a named Pin or a directly constructed Pin. Never
    // interpret frequency or the duty cycle as a GPIO identifier.
    Id pwm_pin(Line line,size_t open) {
        if (auto pin=argument(line,open,"dest")) {
            auto value=lookup(pin->text);
            if (value.family=="machine" && value.type=="Pin") return value.device;
            return module;
        }
        size_t first=open+1;
        auto value=lookup(at(line,first));
        if (value.family!="machine") return module;
        if (value.type.empty() && at(line,first+1)=="." && at(line,first+2)=="Pin") first+=2;
        else if (value.type!="Pin") return module;
        if (at(line,first+1)!="(") return module;
        auto pin=argument(line,first+1,"id");
        if (!pin) return module;
        return out.resource(point(*pin),"machine","pin",pin->text);
    }

    // Match constructors at the start of a simple assignment. A resource is
    // anchored at its argument so a same-line function definition stays unique.
    Binding operation(Line line,size_t start) {
        auto b=lookup(line[start].text);
        size_t i=start;
        if (b.family=="RPi" && at(line,i+1)=="." && at(line,i+2)=="GPIO") {
            b={"RPi.GPIO"};
            i+=2;
        }
        if (b.family.empty()) return {};
        if (b.device!=module) {
            if (at(line,i+1)=="." && i+2<line.size()) {
                access(line,i+2,b.device);
                if (b.type=="Timer" && at(line,i+2)=="init" && at(line,i+3)=="(")
                    callback(line,i+2,"init","callback",SIZE_MAX);
            }
            return {};
        }
        if (b.type.empty() && at(line,i+1)==".") {
            i+=2;
            b.type=at(line,i);
        }
        if (at(line,i+1)!="(") return {};
        if (b.family=="RPi.GPIO") {
            gpio(line,i,b.type);
            return {};
        }
        bool controller=b.type=="Timer" || b.type=="PWM";
        if (b.family=="machine" && controller && start==2 && line[1].text=="=") {
            Text kind=b.type=="PWM"?"pwm":"timer";
            b.device=out.resource(point(line[0]),"machine",kind,line[0].text);
            if (b.device==module) return {};
            out.link(owner(),b.device,point(line[i]),b.type,"configures");
            if (b.type=="Timer") callback(line,i,b.type,"callback",SIZE_MAX);
            else out.link(b.device,pwm_pin(line,i+1),point(line[i]),b.type,"uses");
            return b;
        }
        auto kind=resource_kind(b);
        if (kind.empty()) return {};
        auto arg=argument(line,i+1,b.family=="gpiozero"?"pin":"id");
        if (!arg || arg->text=="None") return {};
        Text name=arg->text;
        if (b.family=="machine" && b.type=="Pin" && (name=="'LED'" || name=="\"LED\"")) name="LED";
        b.device=out.resource(point(*arg),b.family,kind,name);
        out.link(owner(),b.device,point(line[i]),b.type,"configures");
        return b.device==module?Binding{}:b;
    }

    // Recover the owner from the original Python declaration coordinates.
    // Parameters mask devices of the same name in the enclosing scope.
    void statement(Line line,Id indent) {
        while (scopes.size()>1 && indent<=scopes.back().indent) scopes.pop_back();
        if (imports(line)) return;
        if (at(line,0)=="async") line=line.subspan(1);
        if (line.size()>1 && (at(line,0)=="def" || at(line,0)=="class")) {
            auto node=definitions.find(key(line[1].line,line[1].column));
            if (node==definitions.end() || scopes.size()>=128) throw py::InvalidSource{};
            scopes.back().names[line[1].text]={};
            scopes.push_back({indent,node->second,{}});
            size_t i=2;
            for (;i<line.size() && (line[i].depth || line[i].text!=":");++i) {
                if (line[i].word && line[i].depth==1) scopes.back().names[line[i].text]={};
            }
            if (i==line.size()) return;
            line=line.subspan(i+1);
        }
        bool assignment=line.size()>2 && line[0].word && at(line,1)=="=";
        Binding result;
        for (size_t i=assignment?2:0;i<line.size();++i) {
            if (!line[i].word || (i && line[i-1].text==".")) continue;
            auto bound=operation(line,i);
            if (i==2 && assignment) result=bound;
        }
        if (assignment) scopes.back().names[line[0].text]=result;
    }

public:
    Devices(const File& file,Facts& facts):out(file,facts) {
        for (Id i=0;i<facts.nodes.size();++i) {
            auto& n=facts.nodes[i];
            definitions.emplace(key(n.line,n.column),i);
        }
    }

    // Semicolons separate simple statements only outside nested groups.
    void run(Text source) {
        py::Lexer lex(source);
        std::vector<Token> tokens;
        Id indent;
        while (lex.next(tokens,indent)) {
            size_t start=0;
            for (size_t i=0;i<=tokens.size();++i) {
                if (i<tokens.size() && (tokens[i].depth || tokens[i].text!=";")) continue;
                if (i>start) statement(Line(tokens).subspan(start,i-start),indent);
                start=i+1;
            }
        }
        out.finish();
    }
};
}

// Most ordinary Python modules can skip the second lexical pass entirely.
void devices(const File& file,Facts& facts) {
    if (file.text.find("machine")==Text::npos && file.text.find("gpiozero")==Text::npos &&
        file.text.find("RPi")==Text::npos) return;
    auto original=facts.nodes.size();
    try { Devices(file,facts).run(file.text); }
    catch (const py::InvalidSource&) { facts.nodes.resize(original); }
}
}
