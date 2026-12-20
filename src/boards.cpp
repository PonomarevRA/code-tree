#include "boards.hpp"
#include "documents.hpp"
#include <charconv>

namespace ct::boards {
using documents::Lines;
namespace {

// Only retain scalar identifiers. Opaque options, interpolations, paths,
// credentials and command-line expressions must never become graph names.
bool identifier(View text,View extra={}) {
    if (text.empty() || text.size()>192) return false;
    for (char c:text) {
        if ((c>='a' && c<='z') || (c>='A' && c<='Z') || (c>='0' && c<='9')) continue;
        if (c!='_' && c!='-' && extra.find(c)==View::npos) return false;
    }
    return true;
}

// Accept plain settings or a quoted scalar with a trailing comment.
View scalar(View text) {
    text=trim(text);
    if (text.starts_with('"') || text.starts_with('\'')) {
        auto end=text.find(text.front(),1);
        if (end==View::npos) return {};
        auto rest=trim(text.substr(end+1));
        if (!rest.empty() && !rest.starts_with('#') && !rest.starts_with(';')) return {};
        return text.substr(1,end-1);
    }
    return trim(text.substr(0,text.find_first_of("#;")));
}

// A binding is scoped to this manifest, even in a multi-board checkout.
String profileKey(const File& file,View name) {
    return "uses:board-profile:"+file.path+":"+String(name);
}

// PlatformIO permits comma-separated frameworks. A project can declare
// multiple environments, so keep the defaults separate from each target.
void environments(const File& file,Output& out) {
    Lines lines(file.text);
    Id section=missing;
    while (!lines.rest.empty()) {
        auto line=trim(lines.next());
        if (line.empty() || line.starts_with('#') || line.starts_with(';')) continue;
        if (line.starts_with('[')) {
            section=missing;
            auto end=line.find(']');
            if (end==View::npos) continue;
            auto name=trim(line.substr(1,end-1));
            if (name=="env" || (name.starts_with("env:") && identifier(name.substr(4),"."))) {
                section=out.node(lines.location(name),name,"environment");
                out.define(section,profileKey(file,name));
            }
            continue;
        }
        auto sep=line.find('=');
        if (section==missing || sep==View::npos) continue;
        auto key=trim(line.substr(0,sep));
        auto value=scalar(line.substr(sep+1));
        if (key=="extends" && value.starts_with("env:") && identifier(value.substr(4),".")) {
            out.use(section,lines.location(value),value,profileKey(file,value));
            continue;
        }
        if (key!="platform" && key!="board" && key!="framework") continue;
        while (!value.empty()) {
            auto comma=value.find(',');
            auto item=trim(value.substr(0,comma));
            if (identifier(item,".@/")) {
                auto point=lines.location(item);
                auto id=out.node(point,item,key);
                out.child(section,id,point,item);
            }
            if (comma==View::npos || key!="framework") break;
            value=value.substr(comma+1);
        }
    }
}

// Board options may contain arbitrary values. Keep package, arch and board.
View fqbn(View value) {
    auto a=value.find(':');
    if (a==0 || a==View::npos) return {};
    auto b=value.find(':',a+1);
    if (b==View::npos || b==a+1) return {};
    value=value.substr(0,value.find(':',b+1));
    if (value.size()==b+1 || !identifier(value,":.")) return {};
    return value;
}

// Project profiles use indentation. Accept explicit board names only and
// leave unsupported aliases, library metadata and serial options out.
void arduino(const File& file,Output& out) {
    Lines lines(file.text);
    bool profiles=false;
    size_t profileIndent=0;
    Id section=missing;
    while (!lines.rest.empty()) {
        auto raw=lines.next();
        auto line=trim(raw);
        if (line.empty() || line.starts_with('#')) continue;
        auto sep=line.find(':');
        if (sep==View::npos) continue;
        auto key=trim(line.substr(0,sep));
        auto value=scalar(line.substr(sep+1));
        auto indent=size_t(line.data()-raw.data());
        if (!indent) {
            profiles=key=="profiles";
            profileIndent=0;
            section=missing;
            if (key=="default_profile" && identifier(value,".")) {
                auto id=out.node(lines.location(key),key,"profile-selection");
                out.use(id,lines.location(value),value,profileKey(file,value));
            }
            if (key!="default_fqbn") continue;
        } else if (profiles && (!profileIndent || indent<=profileIndent)) {
            profileIndent=indent;
            section=missing;
            if (value.empty() && identifier(key,".")) {
                section=out.node(lines.location(key),key,"profile");
                out.define(section,profileKey(file,key));
            }
            continue;
        } else if (key!="fqbn" || section==missing) continue;
        auto board=fqbn(value);
        if (board.empty()) continue;
        auto point=lines.location(board);
        auto id=out.node(point,board,"board");
        out.child(section,id,point,board);
    }
}

// Keep only literal, non-negative decimal indices within a modest range.
// The disabled sentinel -1 must not generate a shared pin.
bool index(View text) {
    if (text.empty() || text.size()>5) return false;
    unsigned value;
    auto end=text.data()+text.size();
    auto result=std::from_chars(text.data(),end,value);
    return result.ec==std::errc{} && result.ptr==end && value<=65535;
}

// A generic PIN can also be an authentication value. Retain only named
// hardware signals or a GPIO-specific suffix.
bool gpio(View key) {
    if (key.ends_with("_GPIO") || key.ends_with("_GPIO_NUM")) return true;
    for (View suffix:{"_BUTTON_PIN","_LIGHT_PIN","_LED_PIN","_TX_PIN","_RX_PIN","_DATA_PIN",
                      "_SDA_PIN","_SCL_PIN","_MISO_PIN","_MOSI_PIN","_CS_PIN","_SCK_PIN","_RESET_PIN"})
        if (key.ends_with(suffix)) return true;
    return false;
}

// ESP-IDF application Kconfig keys are open ended. Accept only conventional
// resource suffixes and the literal IDF target. Avoid dumping other settings.
void esp(Output& out,Lines& lines,Assignments& assignments,View key,View value) {
    if (!key.starts_with("CONFIG_") || !identifier(key)) return;
    if (key=="CONFIG_IDF_TARGET") {
        if (identifier(value)) out.node(lines.location(value),value,"target");
        return;
    }
    if (!index(value)) return;
    View kind;
    if (gpio(key)) kind="gpio";
    else if (key.ends_with("_DMA_CHANNEL")) kind="dma";
    else if (key.ends_with("_IRQ")) kind="irq";
    else if (key.ends_with("_UART_NUM") || key.ends_with("_UART_PORT_NUM")) kind="uart";
    else if (key.ends_with("_I2C_PORT")) kind="i2c";
    else if (key.ends_with("_SPI_HOST")) kind="spi";
    else return;
    auto owner=out.node(lines.location(key),key,"setting");
    auto pos=lines.location(value);
    while (value.size()>1 && value.front()=='0') value.remove_prefix(1);
    assignments.claim(owner,pos,value,kind,key);
}

// Read CubeMX signal mux assignments, DMA requests and enabled NVIC inputs.
// A port pin and the corresponding external interrupt line are separate claims.
void cube(Output& out,Lines& lines,Assignments& assignments,View key,View value) {
    if (key=="Mcu.Name" || key=="Mcu.CPN" || key=="Mcu.Family") {
        if (identifier(value,".")) out.node(lines.location(value),value,"mcu");
    } else if (key.starts_with("Mcu.IP") && index(key.substr(6)) && identifier(value)) {
        out.node(lines.location(value),value,"peripheral");
    } else if (key.ends_with(".Signal") && identifier(value)) {
        auto pin=key.substr(0,key.size()-7);
        pin=pin.substr(0,pin.find_first_of("- (\\"));
        if (pin.size()<3 || pin[0]!='P' || pin[1]<'A' || pin[1]>'Z' || !index(pin.substr(2))) return;
        auto pos=lines.location(pin);
        Id owner=out.node(lines.location(value),value,"signal");
        assignments.claim(owner,pos,pin,"gpio",value);
        if (value.starts_with("GPXTI") || value.starts_with("GPIO_EXTI")) {
            auto irq=pin.substr(2);
            assignments.claim(owner,{pos.line,pos.column+2},irq,"irq",pin);
        }
    } else if (key.starts_with("Dma.") && key.ends_with(".Instance") && identifier(key,".") && identifier(value)) {
        auto role=key.substr(4,key.find('.',4)-4);
        if (role.empty()) return;
        auto owner=out.node(lines.location(role),role,"dma-request");
        assignments.claim(owner,lines.location(value),value,"dma",role);
    } else if (key.starts_with("NVIC.") && key.ends_with("_IRQn") && identifier(key,".")) {
        if (value=="true" || value.starts_with("true\\:") || value.starts_with("true:"))
            out.node(lines.location(key.substr(5)),key.substr(5),"interrupt");
    }
}

// Iterate key/value entries once. Unknown text is discarded.
void settings(const File& file,Output& out,bool stm32) {
    Lines lines(file.text);
    Assignments assignments(out,file);
    while (!lines.rest.empty()) {
        auto line=trim(lines.next());
        if (line.empty() || line.starts_with('#')) continue;
        auto eq=line.find('=');
        if (eq==View::npos) continue;
        auto key=trim(line.substr(0,eq));
        auto value=scalar(line.substr(eq+1));
        if (stm32) cube(out,lines,assignments,key,value);
        else esp(out,lines,assignments,key,value);
    }
}
}

// One resource vertex and one first owner per file. A collision is a directed
// warning from another claimant to the first. Avoid quadratic expansion on
// popular resources. The physical mapping can differ across board variants.
void Assignments::claim(Id owner,Pos site,View name,View kind,View role,Id scope) {
    auto resource=String(kind)+":"+String(name);
    auto scoped=resource;
    if (scope!=missing) scoped+=":"+std::to_string(scope);
    auto key="configures:board:"+file.path+":"+scoped;
    auto [first,unique]=owners.try_emplace(scoped,Owner{owner,String(role)});
    if (unique) {
        auto id=out.node(site,name,kind,resource);
        out.define(id,key);
        out.define(owner,"conflicts_with:"+key);
    } else if (first->second.id!=owner && first->second.role!=role) {
        out.use(owner,site,resource,"conflicts_with:"+key);
    }
    out.use(owner,site,name,key);
}
}
namespace ct {
std::string board_provider(std::string_view path) {
    auto name=path.substr(path.rfind('/')+1);
    if (name=="platformio.ini") return "native-platformio";
    if (name=="sketch.yaml") return "native-arduino-cli";
    if (name=="sdkconfig" || name=="sdkconfig.defaults" || name.starts_with("sdkconfig.defaults.")) return "native-esp-idf";
    if (name.ends_with(".ioc")) return "native-cubemx";
    if (name.ends_with(".dts") || name.ends_with(".dtsi") || name.ends_with(".overlay")) return "native-devicetree";
    return {};
}

Facts scan_board(const File& file) {
    auto language=board_provider(file.path);
    try {
        symbols::Output out(file,language);
        if (language=="native-devicetree") boards::devicetree(file,out);
        else if (language=="native-platformio") boards::environments(file,out);
        else if (language=="native-arduino-cli") boards::arduino(file,out);
        else if (language=="native-cubemx" || language=="native-esp-idf")
            boards::settings(file,out,language=="native-cubemx");
        return out.finish();
    } catch (const symbols::Invalid&) {
        Facts failed;
        failed.errors=1;
        return failed;
    }
}
}
