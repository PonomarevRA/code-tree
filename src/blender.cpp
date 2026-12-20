#include "design.hpp"
#include "snapshot.hpp"
#include <charconv>

namespace ct::design {
namespace {
// All offsets in this reader refer to the bounded file buffer. A saved
// Blender address is only a join key and is never used as a pointer.
struct Bytes {
    Text data;
    size_t pos=0;

    Text take(size_t n) {
        if (n>data.size()-pos) throw Invalid{};
        auto part=data.substr(pos,n);
        pos+=n;
        return part;
    }

    // Both supported headers encode integers in little endian order.
    uint64_t number(size_t n) {
        auto field=take(n);
        uint64_t value=0;
        for (size_t i=0;i<n;++i) value|=uint64_t(uint8_t(field[i]))<<(8*i);
        return value;
    }

    // NAME and TYPE are zero-terminated string arrays padded to four bytes.
    std::vector<Text> table(Text tag) {
        if (take(4)!=tag) throw Invalid{};
        auto count=number(4);
        if (count>65536) throw Invalid{};
        std::vector<Text> result;
        for (size_t i=0;i<count;++i) {
            size_t end=data.find('\0',pos);
            if (end==Text::npos || end-pos>1024) throw Invalid{};
            result.push_back(take(end-pos));
            take(1);
        }
        take((4-pos%4)%4);
        return result;
    }
};

struct Block {
    Text code;
    uint64_t key;
    size_t type;
    size_t start;
    Text bytes;
};

// Blender 5 enlarged the header and made the payload length 64 bits.
Block read_block(Bytes& input,bool modern) {
    auto tag=input.take(4);
    auto field=input.number(4);
    auto key=input.number(8);
    uint64_t length=field,type=0;
    if (modern) {
        type=field;
        length=input.number(8);
        input.take(8);
    } else {
        type=input.number(4);
        input.take(4);
    }
    if (length>input.data.size()) throw Invalid{};
    return {tag,key,size_t(type),input.pos,input.take(size_t(length))};
}

struct Layout {
    Text type;
    size_t size=0;
    size_t name=Text::npos,width=0;
    std::vector<std::pair<size_t,Text>> links;
};

// Only multiply extents of fixed arrays in the prefix being inspected.
// On an unfamiliar field form, stop interpreting that structure.
size_t field_size(Text field,size_t size) {
    if (field.starts_with('*')) size=8;
    while (true) {
        auto start=field.find('[');
        if (start==Text::npos) return size;
        field.remove_prefix(start+1);
        auto end=field.find(']');
        if (end==Text::npos) return 0;
        unsigned count=0;
        auto n=std::from_chars(field.data(),field.data()+end,count);
        if (n.ec!=std::errc{} || n.ptr!=field.data()+end || !count || size>65535/count) return 0;
        size*=count;
        field.remove_prefix(end+1);
    }
}

// Consult the saved SDNA rather than assuming a particular offset of
// ID.name or Object.data. Padding fields are explicit in Blender DNA.
std::vector<Layout> schema(Text data) {
    Bytes b{data};
    if (b.take(4)!="SDNA") throw Invalid{};
    auto names=b.table("NAME"),types=b.table("TYPE");
    if (b.take(4)!="TLEN") throw Invalid{};
    std::vector<size_t> sizes;
    for (size_t i=0;i<types.size();++i) sizes.push_back(b.number(2));
    b.take((4-b.pos%4)%4);
    if (b.take(4)!="STRC") throw Invalid{};
    size_t count=b.number(4);
    if (count>types.size()) throw Invalid{};
    std::vector<Layout> layouts(count);
    for (auto& layout:layouts) {
        auto type=b.number(2),fields=b.number(2);
        if (type>=types.size()) throw Invalid{};
        layout.type=types[type];
        layout.size=sizes[type];
        bool inspect=layout.type=="ID" || layout.type=="Object" || layout.type=="Scene";
        size_t offset=0;
        for (size_t j=0;j<fields;++j) {
            auto t=b.number(2),n=b.number(2);
            if (n>=names.size() || t>=types.size()) throw Invalid{};
            // Only the fixed prefix contains the selected pointers.
            if (!inspect || j>=64) continue;
            auto name=names[n];
            size_t width=field_size(name,sizes[t]);
            if (!width || width>layout.size-offset) {
                inspect=false;
                continue;
            }
            if (layout.type=="ID" && name.starts_with("name[") && types[t]=="char") {
                layout.name=offset;
                layout.width=width;
                inspect=false;
            } else if (layout.type=="Object" && (name=="*parent" || name=="*data")) {
                layout.links.emplace_back(offset,name=="*parent"?"references":"uses");
                if (name=="*data") inspect=false;
            } else if (layout.type=="Scene" && (name=="*camera" || name=="*world")) {
                layout.links.emplace_back(offset,"uses");
                if (name=="*world") inspect=false;
            }
            offset+=width;
            if (layout.links.size()>2) throw Invalid{};
        }
    }
    return layouts;
}

// Limit extraction to primary datablocks with an ID prefix. Embedded text,
// image buffers, filenames and script contents are deliberately opaque.
Text kind(Text code) {
    if (code=="OB") return "object";
    if (code=="SC") return "scene";
    if (code=="ME") return "mesh";
    if (code=="MA") return "material";
    if (code=="CA") return "camera";
    if (code=="LA") return "light";
    if (code=="WO") return "world";
    if (code=="GR") return "collection";
    if (code=="CU") return "curve";
    if (code=="AR") return "armature";
    if (code=="IM") return "image";
    if (code=="NT") return "node-group";
    return {};
}

// Binary locations are one-based byte columns on a single synthetic line.
void emit(const std::vector<Block>& blocks,const std::vector<Layout>& layouts,Output& out) {
    const Layout* id=nullptr;
    for (auto& layout:layouts)
        if (layout.type=="ID") id=&layout;
    if (!id || id->name==Text::npos || id->width<4 || id->width>514) throw Invalid{};
    std::unordered_map<uint64_t,Id> ids;
    struct Link { Id from; uint64_t key; Point site; Text relation; };
    std::vector<Link> links;
    for (auto& block:blocks) {
        if (block.type>=layouts.size() || block.bytes.size()<id->size) throw Invalid{};
        auto& layout=layouts[block.type];
        if (layout.size>block.bytes.size()) throw Invalid{};
        auto field=block.bytes.substr(id->name,id->width);
        auto end=field.find('\0');
        auto code=block.code.substr(0,2);
        if (!field.starts_with(code) || end==Text::npos || end<=2) throw Invalid{};
        auto name=field.substr(2,end-2);
        try { check_utf8(name); }
        catch (const std::invalid_argument&) { throw Invalid{}; }
        Id node=out.node({1,Id(block.start+id->name+3)},name,kind(code),"blender");
        if (block.key && !ids.emplace(block.key,node).second) throw Invalid{};
        for (auto [offset,relation]:layout.links) {
            Bytes fieldData{block.bytes,offset};
            uint64_t target=fieldData.number(8);
            if (target) links.push_back({node,target,{1,Id(block.start+offset+1)},relation});
        }
    }
    for (const auto& link:links) {
        auto it=ids.find(link.key);
        if (it!=ids.end()) out.edge(link.from,it->second,link.site,link.relation);
    }
}
}

// Reject compressed or unsupported layouts without invoking an external program.
void blender(Text text,Output& out) {
    Bytes input{text};
    if (input.take(7)!="BLENDER") throw Invalid{};
    bool modern=text.starts_with("BLENDER17-01v");
    if (modern) input.take(6);
    else if (input.take(2)!="-v") throw Invalid{};
    for (char c:input.take(modern?4:3)) if (!extra::digit(c)) throw Invalid{};
    std::vector<Block> blocks;
    Text dna;
    for (;;) {
        auto block=read_block(input,modern);
        if (block.code=="ENDB") {
            if (!block.bytes.empty() || input.pos!=text.size()) throw Invalid{};
            break;
        }
        if (block.code=="DNA1") {
            if (!dna.empty()) throw Invalid{};
            dna=block.bytes;
        } else if (block.code[2]==0 && block.code[3]==0 && !kind(block.code.substr(0,2)).empty()) {
            if (blocks.size()>=100000) throw Invalid{};
            blocks.push_back(block);
        }
    }
    emit(blocks,schema(dna),out);
}
}
