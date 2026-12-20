#include "embedded.hpp"
#include <array>

namespace ct::embedded {
namespace {
using Token=extra::Token;
using Tokens=std::vector<Token>;
struct Operation {
    Text kind,relation;
    size_t callback=0; // One-based index, zero means no callback.
};
using Rules=std::unordered_map<Text,Operation>;

// SDK-specific names are only enabled by the selected translation unit.
const Rules& rules(Board board) {
    static const Rules arduino{
        {"pinMode",{"pin","configures"}},{"digitalRead",{"pin","reads"}},
        {"digitalWrite",{"pin","writes"}},{"analogRead",{"pin","reads"}},
        {"analogWrite",{"pin","writes"}},{"tone",{"pin","writes"}},
        {"noTone",{"pin","writes"}},{"pulseIn",{"pin","reads"}},
        {"attachInterrupt",{"interrupt","watches",2}}
    };
    static const Rules pico{
        {"gpio_init",{"pin","configures"}},{"gpio_set_dir",{"pin","configures"}},
        {"gpio_pull_up",{"pin","configures"}},{"gpio_pull_down",{"pin","configures"}},
        {"gpio_set_function",{"pin","configures"}},{"gpio_put",{"pin","writes"}},
        {"gpio_get",{"pin","reads"}},{"gpio_set_irq_enabled",{"pin","watches"}},
        {"gpio_set_irq_enabled_with_callback",{"pin","watches",4}},
        {"adc_gpio_init",{"pin","configures"}},{"adc_select_input",{"adc-channel","configures"}},
        {"pwm_set_gpio_level",{"pin","writes"}},{"i2c_init",{"i2c","configures"}},
        {"i2c_read_blocking",{"i2c","reads"}},{"i2c_write_blocking",{"i2c","writes"}},
        {"spi_init",{"spi","configures"}},{"spi_write_blocking",{"spi","writes"}},
        {"spi_read_blocking",{"spi","reads"}},{"spi_write_read_blocking",{"spi","uses"}},
        {"uart_init",{"uart","configures"}},{"uart_puts",{"uart","writes"}},
        {"uart_getc",{"uart","reads"}},{"pio_add_program",{"pio","uses"}}
    };
    static const Rules esp{
        {"gpio_set_direction",{"pin","configures"}},{"gpio_get_level",{"pin","reads"}},
        {"gpio_set_level",{"pin","writes"}},{"gpio_isr_handler_add",{"pin","watches",2}}
    };
    static const Rules stm{
        {"HAL_GPIO_WritePin",{"pin","writes"}},{"HAL_GPIO_TogglePin",{"pin","writes"}},
        {"HAL_GPIO_ReadPin",{"pin","reads"}}
    };
    if (board==Board::pico) return pico;
    if (board==Board::esp) return esp;
    if (board==Board::stm32) return stm;
    return arduino;
}

Text family(Board board) {
    if (board==Board::pico) return "pico";
    if (board==Board::esp) return "esp-idf";
    if (board==Board::stm32) return "stm32";
    return "arduino";
}

// Inspect a bounded prefix of arguments, skipping nested balanced groups.
// Accept an explicit address-of only for the named callback.
struct Arg { size_t first=0,end=0; };
using Args=std::array<Arg,4>;
Args arguments(const Tokens& ts,size_t open) {
    Args args{};
    size_t start=open+1,slot=0,limit=ts[open].mate;
    for (size_t i=start;i<=limit && slot<args.size() && i-start<128;++i) {
        if (i==limit || ts[i].text==",") {
            args[slot++]={start,i};
            start=i+1;
        } else if (ts[i].mate!=extra::none && ts[i].mate>i) i=ts[i].mate;
    }
    return args;
}

Text single(const Tokens& ts,Arg arg) {
    if (arg.first+1!=arg.end || ts[arg.first].literal) return {};
    return ts[arg.first].text;
}

// Use the receiver as the resource for standard Arduino bus singletons.
void bus(const Tokens& ts,size_t i,Id id,Evidence& out) {
    const auto& receiver=ts[i-2];
    const auto& method=ts[i];
    Text kind,relation;
    if (receiver.text=="Wire" || receiver.text=="Wire1") kind="i2c";
    else if (receiver.text=="SPI" || receiver.text=="SPI1") kind="spi";
    else if (receiver.text=="Serial" || receiver.text=="Serial1" || receiver.text=="Serial2") kind="serial";
    else return;
    Text name=method.text;
    if (name=="begin" || name=="beginTransaction") relation="configures";
    else if (name=="read" || name=="requestFrom" || name=="available") relation="reads";
    else if (name=="write" || name=="print" || name=="println") relation="writes";
    else if (name=="transfer" || name=="beginTransmission" || name=="endTransmission") relation="uses";
    else return;
    auto target=out.resource({receiver.line,receiver.column},"arduino",kind,receiver.text);
    out.link(id,target,{method.line,method.column},name,relation);
}

// Bind direct operands only. Keep symbolic aliases as written and never
// infer a physical header pin or convert interrupt numbers to GPIO numbers.
void operation(const Tokens& ts,size_t i,Board board,Operation rule,Id id,Evidence& out) {
    const auto& token=ts[i];
    auto args=arguments(ts,i+1);
    auto arg=args[0];
    if (arg.first==arg.end) return;
    if (token.text=="attachInterrupt" && arg.end==arg.first+4 &&
        ts[arg.first].text=="digitalPinToInterrupt" && ts[arg.first+1].text=="(" &&
        ts[arg.first+1].mate==arg.end-1) {
        arg={arg.first+2,arg.end-1};
        rule.kind="pin";
    }
    Point point{token.line,token.column};
    auto name=single(ts,arg);
    std::string combined;
    if (board==Board::stm32) {
        auto bit=single(ts,args[1]);
        if (name.empty() || bit.empty() || name.size()+bit.size()>127) return;
        combined=std::string(name)+"."+std::string(bit);
        name=combined;
    }
    auto& pin=ts[arg.first];
    Id target=out.resource({pin.line,pin.column},family(board),rule.kind,name);
    out.link(id,target,point,token.text,rule.relation);
    if (rule.callback) {
        auto cb=args[rule.callback-1];
        if (cb.first<cb.end && ts[cb.first].text=="&") ++cb.first;
        out.callback(id,point,token.text,single(ts,cb));
    }
}
}

// Reuse the native scanner's token pairs and function ranges so comments,
// inactive branches and calls following a closing brace stay out of scope.
void firmware(const File& file,Facts& facts,Board board,const Tokens& ts,const std::vector<Body>& bodies) {
    Evidence out(file,facts);
    const auto& calls=rules(board);
    for (auto body:bodies) {
        auto& fn=facts.nodes.at(body.id);
        bool entry=fn.name=="main";
        if (board==Board::arduino) entry=fn.name=="setup" || fn.name=="loop";
        if (board==Board::esp) entry=fn.name=="app_main";
        if (entry && body.free_zero) out.link(module,body.id,{fn.line,fn.column},fn.name,"entrypoint");
        for (size_t i=body.first;i+1<body.end;++i) {
            if (ts[i+1].text!="(" || ts[i].literal) continue;
            auto prev=ts[i-1].text;
            if (prev==".") {
                bool chained=i>=3 && (ts[i-3].text=="." || ts[i-3].text=="->" || ts[i-3].text=="::");
                if (board==Board::arduino && i>=2 && !chained) bus(ts,i,body.id,out);
                continue;
            }
            if (prev=="->" || prev=="::") continue;
            auto rule=calls.find(ts[i].text);
            if (rule!=calls.end()) operation(ts,i,board,rule->second,body.id,out);
        }
    }
    out.finish();
}
}
