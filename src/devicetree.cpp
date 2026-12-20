#include "boards.hpp"
#include "documents.hpp"
#include <charconv>
#include <unordered_set>

namespace ct::boards {
namespace {
using documents::Lines;

// Token views borrow the source until the file is discarded. Convert offsets
// once, in increasing order, even when a later pass resolves forward labels.
struct Token { View text; Pos pos; };
struct Device {
    Id id,parent;
    Token name,interruptParent{},interruptNumber{},address{};
    bool enabled=true;
    bool wideIRQ=false;
};
struct Claim {
    Id device;
    Token controller,cell;
    View kind;
};

// Permit DTS property and node characters, including vendor prefixes.
bool word(char c) {
    return documents::word(c) || c=='.' || c=='@' || c=='+' || c=='#' || c==',' || c=='/';
}

// Phandle references are identifiers. Arbitrary property strings and path
// expressions cannot be resolved by this scanner.
bool labelName(View name) {
    if (name.empty() || name.size()>256 || (name.front()>='0' && name.front()<='9')) return false;
    for (char c:name) {
        if (c=='_' || (c>='0' && c<='9') || (c>='A' && c<='Z') || (c>='a' && c<='z')) continue;
        return false;
    }
    return true;
}

// A quoted include is a dependency within the input graph only. Do not read
// the host filesystem or let parent traversal escape the snapshot root.
String relative_path(View path,View spec) {
    if (spec.empty() || spec.starts_with('/') || spec.size()>1024) return {};
    for (char c:spec) if (!documents::word(c) && c!='/' && c!='.') return {};
    auto dir=documents::fs::path(path).parent_path();
    auto target=(dir/spec).lexically_normal().generic_string();
    if (target.starts_with("../") || target.size()>4096) return {};
    if (!target.ends_with(".dtsi") && !target.ends_with(".dts")) return {};
    return target;
}

// Use decimal resource numbers so 0x0a and 10 share an endpoint.
// Expressions and macros require controller-specific preprocessing.
String number(View cell) {
    int base=10;
    if (cell.starts_with("0x") || cell.starts_with("0X")) {
        cell.remove_prefix(2);
        base=16;
    }
    unsigned n;
    auto end=cell.data()+cell.size();
    auto parsed=std::from_chars(cell.data(),end,n,base);
    if (parsed.ec!=std::errc{} || parsed.ptr!=end) return {};
    return std::to_string(n);
}

class Tree {
    const File& file;
    Output& out;
    Lines positions;
    struct Include { Token name; String path; };
    std::vector<Include> dependencies;
    std::vector<Device> devices;
    std::vector<Id> stack;
    std::unordered_set<String> imports;
    std::unordered_map<View,Id> labels;
    std::vector<std::pair<Id,Token>> references;
    std::vector<Claim> claims;
    size_t left=32u<<20;

    // Bound preparatory storage even if almost no nodes reach the output.
    void charge(size_t amount) {
        if (amount>left) throw Invalid{};
        left-=amount;
    }

    // Consume a quoted value, word or delimiter without interpreting escapes.
    // Strings remain lexical tokens, so a fake "&label" cannot create edges.
    Token token(View& input) {
        auto start=input;
        auto at=positions.location(input);
        char first=input.front();
        input.remove_prefix(1);
        if (first=='"') {
            while (!input.empty()) {
                auto c=input.front();
                input.remove_prefix(1);
                if (c=='"') return {start.substr(0,start.size()-input.size()),at};
                if (c=='\\' && !input.empty()) input.remove_prefix(1);
            }
            throw Invalid{};
        }
        if (word(first) && first!=',') {
            while (!input.empty() && word(input.front())) {
                if (input.starts_with("//") || input.starts_with("/*")) break;
                input.remove_prefix(1);
            }
        }
        return {start.substr(0,start.size()-input.size()),at};
    }

    // Consume one literal include, exposing only resolved graph dependencies.
    void include(View& input) {
        while (!input.empty() && space(input.front())) input.remove_prefix(1);
        if (input.empty() || (input.front()!='"' && input.front()!='<')) return;
        auto end=input.find(input.front()=='"'?'"':'>',1);
        if (end==View::npos) throw Invalid{};
        auto name=input.substr(1,end-1);
        input.remove_prefix(end+1);
        auto target=relative_path(file.path,name);
        if (target.empty()) return;
        charge(192+2*target.size());
        imports.insert(target);
        dependencies.push_back({{name,positions.location(name)},target});
    }

    // Bind labels to their owning device. Overlay targets such as &uart0
    // refer to the base device, so they never export a competing label.
    void open(const std::vector<Token>& stmt) {
        if (stmt.empty() || stack.size()>=256) throw Invalid{};
        auto name=stmt.back();
        bool overlay=stmt.size()>1 && stmt[stmt.size()-2].text=="&";
        if (name.text.size()>256 || !word(name.text.front())) throw Invalid{};
        charge(384);
        Id parent=stack.empty()?missing:stack.back();
        Id id=out.node(name.pos,name.text,overlay?"overlay":"device");
        if (parent!=missing) out.child(devices[parent].id,id,name.pos,name.text);
        stack.push_back(Id(devices.size()));
        devices.push_back({id,parent,name});
        if (overlay && labelName(name.text)) references.emplace_back(id,name);
        for (size_t n=1;n<stmt.size();++n) {
            if (stmt[n].text!=":") continue;
            auto label=stmt[n-1];
            if (!labelName(label.text)) throw Invalid{};
            auto [found,unique]=labels.emplace(label.text,stack.back());
            if (!unique) found->second=missing;
            out.define(id,"uses:dts:"+file.path+":"+String(label.text));
            auto alias=out.node(label.pos,label.text,"device-label");
            out.child(id,alias,label.pos,label.text);
        }
    }

    // Properties may contain multiple controller references. Keep the first
    // numeric cell per phandle only for resource classes with an explicit key.
    void property(const std::vector<Token>& stmt) {
        if (stack.empty() || stmt.size()<3 || stmt[1].text!="=") return;
        auto key=stmt[0].text;
        auto current=stack.back();
        auto& device=devices[current];
        if (key=="status") {
            device.enabled=stmt[2].text=="\"okay\"" || stmt[2].text=="\"ok\"";
            return;
        }
        // Simple address cells and explicit interrupt parents are interpreted
        // after parsing, since the parent can appear after an interrupts property.
        if (stmt[2].text=="<" && stmt.size()>=5) {
            if (key=="interrupt-parent" && stmt[3].text=="&") device.interruptParent=stmt[4];
            if (key=="interrupts") device.interruptNumber=stmt[3];
            if (key=="reg" && stmt.size()==5 && stmt[4].text==">") device.address=stmt[3];
            if (key=="#interrupt-cells")
                device.wideIRQ=stmt[3].text!="1" && stmt[3].text!="2";
        }
        View kind;
        if (key=="gpios" || key.ends_with("-gpios") || key.ends_with("-gpio")) kind="gpio";
        else if (key=="interrupts-extended") kind="irq";
        else if (key=="dmas") kind="dma";
        for (size_t i=2;i<stmt.size();++i) {
            auto item=stmt[i];
            if (key=="compatible" && item.text.starts_with('"')) {
                auto name=item.text.substr(1,item.text.size()-2);
                if (name.empty() || name.size()>192) continue;
                bool valid=true;
                for (char c:name) if (!word(c)) valid=false;
                if (!valid) continue;
                Pos point{item.pos.line,item.pos.column+1};
                auto id=out.node(point,name,"compatible");
                out.child(device.id,id,point,name);
            }
            if (item.text!="&" || i+1>=stmt.size()) continue;
            auto ref=stmt[++i];
            if (!labelName(ref.text)) continue;
            charge(128);
            references.emplace_back(device.id,ref);
            if (!kind.empty() && i+1<stmt.size()) claims.push_back({current,ref,stmt[i+1],kind});
        }
    }

    // The first token can itself be a label or the root slash. Allocate
    // the file anchor after parsing so its coordinate stays distinct.
    void linkDependencies() {
        if (devices.empty() && dependencies.empty()) return;
        auto anchor=out.anchor("device-tree");
        out.define(anchor,"includes:dts:"+file.path);
        for (auto& inc:dependencies)
            out.use(anchor,inc.name.pos,inc.name.text,"includes:dts:"+inc.path);
        for (auto& device:devices) {
            if (device.parent==missing)
                out.child(anchor,device.id,device.name.pos,device.name.text);
        }
        for (auto [id,ref]:references) {
            bool local=labels.contains(ref.text);
            auto& scope=(!local && imports.size()==1)?*imports.begin():file.path;
            out.use(id,ref.pos,ref.text,"uses:dts:"+scope+":"+String(ref.text));
        }
    }

    // Ignore ambiguous controller labels and known wide interrupt specifiers,
    // where the first cell can identify an interrupt class rather than a line.
    void resource(Assignments& assignments,const Device& device,Token controller,Token cell,View kind) {
        if (!device.enabled || !labelName(controller.text) || cell.text.empty()) return;
        auto found=labels.find(controller.text);
        if (found!=labels.end()) {
            if (found->second==missing) return;
            auto& node=devices[found->second];
            if (!node.enabled || (kind=="irq" && node.wideIRQ)) return;
        }
        auto index=number(cell.text);
        if (index.empty()) return;
        auto name=String(controller.text)+"."+index;
        assignments.claim(device.id,cell.pos,name,kind,std::to_string(device.id));
    }

    // Parents precede their children. Propagate effective status before
    // evaluating any forward controller or bus references.
    void bind() {
        for (auto& device:devices) {
            if (device.parent==missing) continue;
            auto& parent=devices[device.parent];
            if (!parent.enabled) device.enabled=false;
            if (device.interruptParent.text.empty()) device.interruptParent=parent.interruptParent;
        }
        Assignments assignments(out,file);
        for (auto& device:devices) {
            resource(assignments,device,device.interruptParent,device.interruptNumber,"irq");
            if (device.parent==missing || !device.enabled || device.address.text.empty()) continue;
            auto& bus=devices[device.parent];
            View kind;
            if (bus.name.text.starts_with("i2c@")) kind="i2c-address";
            else if (bus.name.text.starts_with("spi@")) kind="spi-chip-select";
            else continue;
            auto address=number(device.address.text);
            if (address.empty()) continue;
            auto name=String(bus.name.text)+"."+address;
            // Identically named buses under different parents are distinct.
            assignments.claim(device.id,device.address.pos,name,kind,std::to_string(device.id),bus.id);
        }
        for (auto& claim:claims)
            resource(assignments,devices[claim.device],claim.controller,claim.cell,claim.kind);
        linkDependencies();
    }

    // Drop a comment or a preprocessor line without inspecting its payload.
    static void skipLine(View& input) {
        auto end=input.find('\n');
        input.remove_prefix(end==View::npos?input.size():end);
    }

public:
    Tree(const File& source,Output& output):file(source),out(output),positions(file.text) {}

    // Parse statements at the current depth. Skip conditional preprocessing
    // blocks because the stream does not carry the DTS preprocessor state.
    void scan() {
        View input=file.text;
        std::vector<Token> statement;
        size_t conditional=0;
        while (!input.empty()) {
            if (space(input.front())) { input.remove_prefix(1); continue; }
            if (input.starts_with("//")) {
                skipLine(input);
                continue;
            }
            if (input.starts_with("/*")) {
                auto end=input.find("*/",2);
                if (end==View::npos) throw Invalid{};
                input.remove_prefix(end+2);
                continue;
            }
            auto item=token(input);
            auto value=item.text;
            if (value=="#if" || value=="#ifdef" || value=="#ifndef") ++conditional;
            if (conditional || value=="#define" || value=="#undef") {
                if (value=="#endif") --conditional;
                if (value.starts_with('#')) skipLine(input);
                continue;
            }
            if (value=="#include" || value=="/include/") include(input);
            else if (value=="{") open(statement);
            else if (value=="}") {
                if (stack.empty() || !statement.empty()) throw Invalid{};
                stack.pop_back();
            } else if (value==";") property(statement);
            else {
                if (statement.size()>=32768) throw Invalid{};
                statement.push_back(item);
                continue;
            }
            statement.clear();
        }
        if (!stack.empty() || !statement.empty() || conditional) throw Invalid{};
        bind();
    }
};
}

void devicetree(const File& file,Output& out) {
    Tree(file,out).scan();
}
}
