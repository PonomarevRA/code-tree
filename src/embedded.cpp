#include "embedded.hpp"
#include "design.hpp"
#include <stdexcept>
#include <filesystem>

namespace ct::embedded {
// One directory identifies one group of tabs, independent of arrival order.
std::string sketch_scope(Text path) {
    return "sketch:"+std::filesystem::path(path).parent_path().generic_string()+":";
}

// Require an explicit sketch suffix or an active SDK include. Never infer
// a board from a common function name such as setup, read or main.
Board detect(Text path,const std::vector<Include>& includes) {
    if (sketch(path)) return Board::arduino;
    Board board=Board::none;
    for (auto& inc:includes) {
        Text h=inc.path;
        if (h=="Arduino.h" || h=="WProgram.h") return Board::arduino;
        if (h.starts_with("pico/") || h=="hardware/gpio.h" || h=="hardware/adc.h" ||
            h=="hardware/i2c.h" || h=="hardware/spi.h" || h=="hardware/uart.h" || h=="hardware/pio.h")
            board=Board::pico;
        if (h=="driver/gpio.h" || h=="esp_system.h") board=Board::esp;
        if (h.starts_with("stm32") && (h.ends_with("_hal.h") || h.ends_with("_hal_gpio.h")))
            board=Board::stm32;
    }
    return board;
}

// Store owned names because appending resource nodes can move short strings.
Evidence::Evidence(const File& input,Facts& output):file(input),facts(output) {
    for (Id i=0;i<facts.nodes.size();++i) {
        auto& node=facts.nodes[i];
        if (node.kind!="function") continue;
        auto [entry,unique]=handlers.emplace(node.name,i);
        if (!unique) entry->second=module;
    }
}

// Serialize file-relative endpoints. The source line is the API operation,
// while the target location is the first observed resource or named handler.
void Evidence::link(Id source,Id target,Point site,Text api,Text relation) {
    if (target==module) return;
    size_t cost=64+api.size()+relation.size();
    if (cost>budget) return;
    budget-=cost;
    data.number(source);
    data.number(target);
    data.number(site.line);
    data.number(site.column);
    data.text(api);
    data.text(relation);
}

// Registration is distinct from a synchronous invocation. Ambiguous names
// remain unlinked. Sketch tabs additionally share named zero-argument handlers.
void Evidence::callback(Id source,Point site,Text api,Text name) {
    if (name.empty() || name.size()>256) return;
    if (sketch(file.path)) {
        auto key=sketch_scope(file.path)+std::string(name);
        size_t cost=96+key.size()*2+name.size();
        if (cost>budget) return;
        budget-=cost;
        facts.requires_keys.push_back(key);
        Writer lookup;
        lookup.number(source);
        lookup.number(site.line);
        lookup.number(site.column);
        lookup.text(name);
        lookup.text("callback:"+key);
        lookup.number(0);
        facts.references+=lookup.data;
        return;
    }
    auto hit=handlers.find(std::string(name));
    if (hit!=handlers.end()) link(source,hit->second,site,api,"registers");
}

// Require a bounded identifier or decimal number. Opaque literal contents
// and expressions must never enter the graph as pin names.
Id Evidence::resource(Point at,Text family,Text kind,Text name) {
    if (name.empty() || name.size()>128) return module;
    for (unsigned char c:name)
        if (!extra::initial(c) && !extra::digit(c) && c!='.') return module;
    auto signature=std::string(family)+"."+std::string(kind)+":"+std::string(name);
    if (auto found=resources.find(signature);found!=resources.end()) return found->second;
    size_t cost=256+file.path.size()+signature.size()*2;
    if (cost>budget) return module;
    budget-=cost;
    Id id=Id(facts.nodes.size());
    resources.emplace(signature,id);
    const char* provider="native-cpp";
    if (file.path.ends_with(".py")) provider="native-python";
    else if (file.path.ends_with(".c")) provider="native-c";
    facts.nodes.push_back({file.path,at.line,at.column,std::string(name),std::string(kind),signature,provider});
    return id;
}

// A matching symbolic pin is a navigation hint, never proof of wiring.
// Conventional sibling src/ and hardware/ folders share the parent scope.
// Separate schematic and PCB namespaces allow a match in both files.
void net_keys(const File& file,Facts& facts) {
    auto directory=std::filesystem::path(file.path).parent_path();
    if (directory.filename()=="src" || directory.filename()=="hardware")
        directory=directory.parent_path();
    auto scope=directory.generic_string()+":";
    bool board=design_provider(file.path)=="native-kicad";
    bool schematic=board && (file.path.back()=='h' || file.path.back()=='H');
    size_t remaining=16u<<20;
    Writer definitions,uses;
    for (Id i=0;i<facts.nodes.size();++i) {
        const auto& n=facts.nodes[i];
        if (n.kind!=(board?"net":"pin") || n.name.empty() || n.name.size()>128 ||
            !extra::initial(n.name.front())) continue;
        size_t cost=512+4*(scope.size()+n.name.size());
        if (cost>remaining) break;
        remaining-=cost;
        for (Text type:{"sch:","pcb:"}) {
            if (board && schematic!=(type=="sch:")) continue;
            auto key="net:"+std::string(type)+scope+n.name;
            if (board) {
                definitions.number(i);
                definitions.text(key);
                definitions.number(0);
                definitions.number(0);
                facts.provides.push_back(key);
            } else {
                uses.number(i);
                uses.number(n.line);
                uses.number(n.column);
                uses.text(n.name);
                uses.text(key);
                uses.number(0);
                facts.requires_keys.push_back(key);
            }
        }
    }
    facts.declarations+=definitions.data;
    facts.references+=uses.data;
}

// Translate only after final syntax and module ordinals are known. The same
// path is used by ordinary builds, mapped candidate updates and live edits.
void bind(const Facts& facts,Id base,Graph& graph) {
    Reader in{facts.hardware};
    while (!in.empty()) {
        Id source=in.number(),target=in.number();
        if (source==module) source=Id(facts.nodes.size()-1);
        if (source>=facts.nodes.size() || target>=facts.nodes.size() || target>=module-base)
            throw std::runtime_error("bad hardware endpoint");
        Site site{in.number(),in.number(),std::string(in.text()),std::string(in.text())};
        graph.edges.push_back({source,base+target,std::move(site)});
    }
}
}
