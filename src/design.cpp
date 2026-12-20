#include "design.hpp"

namespace ct {
// Classify only explicit design extensions. STEP and OpenSCAD commonly use capitals.
std::string design_provider(std::string_view path) {
    auto dot=path.rfind('.');
    if (dot==path.npos || path.size()-dot>10) return {};
    std::string ext(path.substr(dot));
    for (char& c:ext)
        if (c>='A' && c<='Z') c+=32;
    if (ext==".kicad_sch" || ext==".kicad_pcb") return "native-kicad";
    if (ext==".stp" || ext==".step") return "native-step";
    if (ext==".scad") return "native-openscad";
    if (path.ends_with(".blend")) return "native-blender";
    return {};
}

namespace design {
// Include the family in signatures to distinguish equal names in different kinds.
Id Output::node(Point site,Text name,Text kind,Text family) {
    if (name.empty() || name.size()>512 || name.find_first_of("\r\n\0",0,3)!=Text::npos)
        throw Invalid{};
    size_t cost=256+file.path.size()+2*name.size()+family.size()+2*kind.size();
    if (cost>left) throw Invalid{};
    left-=cost;
    auto signature=std::string(family)+"."+std::string(kind)+":"+std::string(name);
    auto id=Id(facts.nodes.size());
    facts.nodes.push_back({file.path,site.line,site.column,std::string(name),std::string(kind),signature,provider});
    return id;
}

// Keep relation sites local so incremental rebinding can relocate endpoints.
void Output::edge(Id source,Id target,Point site,Text relation) {
    const auto& name=facts.nodes.at(target).name;
    // A partial assembly is misleading. Match the Evidence writer budget
    // and discard all local claims if this file cannot be represented.
    size_t cost=64+name.size()+relation.size();
    if (cost>edge_budget) throw Invalid{};
    edge_budget-=cost;
    evidence.link(source,target,site,name,relation);
}

// A CRLF pair is one physical newline. The host validates UTF-8 for text files.
void Cursor::step() {
    if (rest.empty()) throw Invalid{};
    unsigned char c=rest.front();
    rest.remove_prefix(1);
    if (c=='\r' || c=='\n') {
        if (c=='\r' && peek()=='\n') rest.remove_prefix(1);
        ++at.line;
        at.column=1;
    } else if ((c&192)!=128) at.column+=1+(c>=240);
}

// Skip quoted literals, including doubled single quotes in STEP exchange files.
Text Cursor::quoted(char delimiter) {
    step();
    auto start=rest;
    while (!rest.empty()) {
        auto length=start.size()-rest.size();
        char c=peek();
        step();
        if (c==delimiter) {
            if (delimiter!='\'' || peek()!=delimiter) return start.substr(0,length);
            step();
        } else if (c=='\\' && delimiter=='"') step();
    }
    throw Invalid{};
}

// Consume whitespace between atoms, preserving physical line numbers.
void Cursor::space() {
    while (peek()==' ' || peek()=='\t' || peek()=='\n' || peek()=='\r') step();
}

namespace {
struct Reference { Id source; Point site; Text key; };
using Index=std::unordered_map<Text,Id>;

// Leave ambiguous and external names unresolved without opening another file.
void resolve(Output& out,const Index& defs,const std::vector<Reference>& uses) {
    for (const auto& ref:uses) {
        auto target=defs.find(ref.key);
        if (target!=defs.end() && target->second!=embedded::module)
            out.edge(ref.source,target->second,ref.site,"references");
    }
}

// Skip comments and values. Only the DATA statements can define entities.
Text step_token(Cursor& c,Point& at) {
    for (;;) {
        c.space();
        at=c.at;
        char ch=c.peek();
        if (!ch) return {};
        if (c.rest.starts_with("/*")) {
            c.step();
            c.step();
            while (!c.rest.starts_with("*/")) c.step();
            c.step();
            c.step();
        } else if (ch=='\'' || ch=='"') {
            c.quoted(ch);
            return "?";
        } else {
            auto start=c.rest;
            c.step();
            if (ch=='#') {
                if (!extra::digit(c.peek())) throw Invalid{};
                while (extra::digit(c.peek())) c.step();
            } else if (extra::initial(ch)) {
                while (extra::initial(c.peek()) || extra::digit(c.peek())) c.step();
            }
            auto size=start.size()-c.rest.size();
            if (size>256) throw Invalid{};
            return start.substr(0,size);
        }
    }
}

// Use entity numbers as identities and entity classes in display names.
// Keep forward references until all instances have been encountered.
void step(Text text,Output& out) {
    Cursor cursor{text};
    std::vector<Reference> refs;
    Index defs;
    Point site;
    bool data=false;
    Id current=embedded::module;
    for (;;) {
        auto token=step_token(cursor,site);
        if (token.empty()) break;
        if (!data) {
            if (token=="DATA" && step_token(cursor,site)==";") data=true;
        } else if (token=="ENDSEC" && current==embedded::module) data=false;
        else if (token==";") current=embedded::module;
        else if (token.starts_with('#')) {
            if (current!=embedded::module) {
                if (refs.size()>=262144) throw Invalid{};
                refs.push_back({current,site,token});
                continue;
            }
            auto position=site;
            if (step_token(cursor,site)!="=") throw Invalid{};
            auto type=step_token(cursor,site);
            if (type=="(") type="COMPLEX";
            else if (type.empty() || !extra::initial(type.front()) || step_token(cursor,site)!="(")
                throw Invalid{};
            auto name=std::string(token)+" "+std::string(type);
            current=out.node(position,name,"entity","step");
            if (!defs.emplace(token,current).second) throw Invalid{};
        }
    }
    if (data) throw Invalid{};
    resolve(out,defs,refs);
}

// Treat only known OpenSCAD operations as primitives. An unresolved helper
// may belong to an unloaded external library and must not become a shape.
bool primitive(Text name) {
    constexpr Text names[]={"cube","sphere","cylinder","polyhedron","circle","square","polygon",
                            "text","union","difference","intersection","hull","minkowski",
                            "linear_extrude","rotate_extrude","projection","surface","import"};
    for (auto known:names) if (name==known) return true;
    return false;
}

struct Body { size_t begin,end; Id owner; };
using Tokens=std::vector<extra::Token>;

// Index top-level declarations before linking forward references.
std::vector<Body> bodies(const Tokens& tokens,Index& defs,Output& out) {
    std::vector<Body> result;
    for (size_t i=0;i+2<tokens.size();++i) {
        const auto& t=tokens[i];
        if (t.text=="{") { i=t.mate; continue; }
        if (t.text!="module" && t.text!="function") continue;
        const auto& name=tokens[i+1];
        if (name.literal || !extra::initial(name.text.front()) || tokens[i+2].text!="(") continue;
        size_t first=tokens[i+2].mate+1;
        if (first>=tokens.size()) throw Invalid{};
        size_t end=first;
        if (tokens[first].text=="{") end=tokens[first].mate;
        else while (end<tokens.size() && tokens[end].text!=";") ++end;
        if (end>=tokens.size()) throw Invalid{};
        auto kind=t.text=="module"?"scad-module":"function";
        Id source=out.node({name.line,name.column},name.text,kind,"scad");
        auto [entry,unique]=defs.emplace(name.text,source);
        if (!unique) entry->second=embedded::module;
        result.push_back({first,end,source});
        i=end;
    }
    return result;
}

// Scope operations to the enclosing definition. For top-level operations
// use a model anchor on the first opening parenthesis, away from identifiers.
void scad(Text text,Output& out) {
    Tokens tokens;
    try { tokens=extra::Lexer(text,extra::Language::unsupported).run(); }
    catch (const extra::Invalid&) { throw Invalid{}; }
    Index defs;
    auto ranges=bodies(tokens,defs,out);
    size_t range=0;
    Id model=embedded::module;
    for (size_t i=0;i+1<tokens.size();++i) {
        const auto& t=tokens[i];
        if (t.literal || !extra::initial(t.text.front()) || tokens[i+1].text!="(") continue;
        if (i && (tokens[i-1].text=="module" || tokens[i-1].text=="function")) continue;
        while (range<ranges.size() && ranges[range].end<=i) ++range;
        Point where{t.line,t.column};
        Id target=embedded::module;
        auto it=defs.find(t.text);
        if (it!=defs.end()) target=it->second;
        else if (primitive(t.text)) target=out.node(where,t.text,"operation","scad");
        if (target==embedded::module) continue;
        Id owner;
        if (range<ranges.size() && ranges[range].begin<=i) owner=ranges[range].owner;
        else {
            if (model==embedded::module)
                model=out.node({tokens[i+1].line,tokens[i+1].column},"geometry","model","scad");
            owner=model;
        }
        out.edge(owner,target,where,out.kind(target)=="function"?"uses":"instantiates");
    }
}
}
}

// Never publish partial design evidence from a malformed document.
Facts scan_design(const File& file) {
    try {
        auto provider=design_provider(file.path);
        design::Output out(file,provider);
        if (provider=="native-step") design::step(file.text,out);
        if (provider=="native-openscad") design::scad(file.text,out);
        if (provider=="native-blender") design::blender(file.text,out);
        if (provider=="native-kicad") {
            char last=file.path.back();
            design::kicad(file.text,out,last=='b' || last=='B');
        }
        return out.finish();
    } catch (const design::Invalid&) {
        Facts result;
        result.errors=1;
        return result;
    }
}
}
