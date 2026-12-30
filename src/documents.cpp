#include "native_diagnostic.hpp"
#include "documents.hpp"
#include "regex.hpp"

namespace ct {
std::string document_provider(std::string_view path) {
    bool yaml=path.ends_with(".yaml") || path.ends_with(".yml");
    bool chart=path.starts_with("templates/") || path.find("/templates/")!=path.npos;
    auto name=path.substr(path.rfind('/')+1);
    if ((chart && (yaml || name=="NOTES.txt")) || name=="helmfile.yaml" || name=="helmfile.yml" ||
        path.ends_with(".tpl") || path.ends_with(".gotmpl") || path.ends_with(".helm"))
        return "native-helm";
    if (path.ends_with(".typ")) return "native-typst";
    if (path.ends_with(".adoc") || path.ends_with(".asciidoc") || path.ends_with(".asc")) return "native-asciidoc";
    if (path.ends_with(".rst") || path.ends_with(".rest")) return "native-rst";
    if (path.ends_with(".org")) return "native-org";
    if (path.ends_with(".l") || path.ends_with(".lex") || path.ends_with(".flex")) return "native-flex";
    if (path.ends_with(".peg") || path.ends_with(".peggy") || path.ends_with(".pegjs")) return "native-peg";
    if (path.ends_with(".lark")) return "native-lark";
    if (path.ends_with(".ebnf")) return "native-ebnf";
    if (path.ends_with(".xsl") || path.ends_with(".xslt")) return "native-xslt";
    if (path.ends_with(".cairo")) return "native-cairo";
    if (path.ends_with(".tact")) return "native-tact";
    if (path.ends_with(".fc") || path.ends_with(".func")) return "native-func";
    if (path.ends_with(".abi") || path.ends_with(".abi.json")) return "native-evm-abi";
    if (path.ends_with(".evm") || path.ends_with(".evm.hex") || path.ends_with(".bin-runtime"))
        return "native-evm-bytecode";
    if (path.ends_with(".sol")) return "native-solidity";
    if (path.ends_with(".vy") || path.ends_with(".vyi")) return "native-vyper";
    if (path.ends_with(".move")) return "native-move";
    if (path.ends_with(".lean")) return "native-lean";
    if (path.ends_with(".agda")) return "native-agda";
    if (path.ends_with(".idr")) return "native-idris";
    if (path.ends_with(".rt")) return "native-rattle";
    if (path.ends_with(".antt")) return "native-antt";
    if (path.ends_with(".regex") || path.ends_with(".regexp")) return "native-regex";
    if (path.ends_with(".xpath")) return "native-xpath";
    if (path.ends_with(".xq") || path.ends_with(".xqm") || path.ends_with(".xquery") || path.ends_with(".xql")) return "native-xquery";
    if (path.ends_with(".tex") || path.ends_with(".latex") || path.ends_with(".ltx") ||
        path.ends_with(".sty") || path.ends_with(".cls")) return "native-tex";
    if (path.ends_with(".bib")) return "native-bibtex";
    if (path.ends_with(".g4")) return "native-antlr";
    if (path.ends_with(".y") || path.ends_with(".yy") || path.ends_with(".yacc")) return "native-bison";
    if (name=="build.xml" || name.ends_with(".ant") || name.ends_with(".ant.xml") ||
        name.ends_with("-build.xml") || (name.starts_with("build-") && name.ends_with(".xml")))
        return "native-ant";
    if (yaml) return "native-yaml";
    if (path.ends_with(".toml")) return "native-toml";
    if (path.ends_with(".md") || path.ends_with(".markdown") || path.ends_with(".MD")) return "native-markdown";
    return {};
}
}

namespace ct::documents {

// Restrict display keys to simple quoted or bare names. Values and comments
// never enter declaration records, including multiline scalar contents.
static View key_name(View raw) {
    auto key=trim(raw);
    if (key.size()>1024 || key.empty()) return {};
    if (key=="<<") return key;
    if (key.size()>=2 && (key.front()=='"' || key.front()==39) && key.front()==key.back())
        return key.substr(1,key.size()-2);
    for (char c:key) if (!word(c) && c!='.' && c!='/' && c!=' ' && c!='~') return {};
    return key;
}

// Read alias entries in a single-line flow sequence. Quoted scalars,
// nested collections and comments cannot contribute top-level aliases.
static void yaml_aliases(View value,View prefix,Id id,Lines& lines,Output& out) {
    unsigned depth=0;
    char quote=0;
    bool entry=true;
    for (size_t i=1;i<value.size();++i) {
        char c=value[i];
        if (quote) {
            if (quote=='"' && c=='\\') ++i;
            else if (c==quote) quote=0;
            continue;
        }
        if (space(c)) continue;
        if (c=='#') break;
        if (c=='"' || c==39) { quote=c; entry=false; continue; }
        if (c=='[' || c=='{') { ++depth; entry=false; continue; }
        if (c==']' || c=='}') {
            if (!depth) break;
            --depth;
            continue;
        }
        if (depth) continue;
        if (entry && c=='*') {
            size_t end=i+1;
            while (end<value.size() && word(value[end])) ++end;
            auto label=value.substr(i+1,end-i-1);
            auto next=value.find_first_not_of(" \t",end);
            if (!label.empty() && label.size()<=256 && next!=View::npos &&
                (value[next]==',' || value[next]==']'))
                out.use(id,lines.location(label),label,String(prefix)+String(label));
        }
        entry=c==',';
    }
}

// YAML mappings, sequence members, anchors and aliases. Repeated document
// boundaries reset both the indentation stack and the anchor namespace.
static void yaml(const File& file,Output& out) {
    struct Parent { size_t indent; Id id; String path; };
    std::vector<Parent> stack;
    Lines lines(file.text);
    size_t block=View::npos,doc=0;
    auto filename=fs::path(file.path).filename();
    bool values=filename=="values.yaml" || filename=="values.yml";
    auto root=chart_root(file.path);
    while (!lines.rest.empty()) {
        auto raw=lines.next();
        auto line=trim(raw);
        if (line.empty() || line.front()=='#') continue;
        size_t indent=line.data()-raw.data();
        if (block!=View::npos && indent>block) continue;
        block=View::npos;
        // A trailing comment on a document boundary cannot extend the
        // previous document's anchor namespace into the next document.
        if (!indent && (line.starts_with("---") || line.starts_with("..."))) {
            auto tail=line.substr(3);
            if (tail.empty() || (space(tail.front()) && trim(tail).starts_with('#'))) {
                stack.clear();
                ++doc;
                continue;
            }
        }
        if (line.starts_with("- |") || line.starts_with("- >")) { block=indent; continue; }
        if (line.starts_with("- ")) {
            while (!stack.empty() && stack.back().indent>=indent) stack.pop_back();
            line=trim(line.substr(2));
            indent=line.data()-raw.data();
        }
        while (!stack.empty() && stack.back().indent>=indent) stack.pop_back();
        auto sep=line.find(':');
        if (line.starts_with('"') || line.starts_with(char(39))) {
            auto close=line.find(line.front(),1);
            if (close==View::npos) continue;
            sep=line.find(':',close+1);
        }
        if (sep==View::npos || (sep+1<line.size() && !space(line[sep+1]))) continue;
        auto key=key_name(line.substr(0,sep));
        auto value=trim(line.substr(sep+1));
        // Indented continuation lines of a scalar cannot introduce mapping keys.
        if (!value.empty() && !value.starts_with('#') && !value.starts_with('&')) block=indent;
        if (key.empty()) continue;
        String path=stack.empty()?String(key):stack.back().path+"."+String(key);
        if (path.size()>4096 || stack.size()>128) throw Invalid{};
        auto pos=lines.location(key);
        Id id=out.node(pos,key,"yaml-key",path);
        if (!stack.empty()) out.child(stack.back().id,id,pos,key);
        if (values && key.find('.')==View::npos) out.define(id,"reads:values:"+root+":"+path);
        if (filename=="Chart.yaml" && stack.empty()) out.define(id,"reads:chart:"+root+":"+path);
        if (value.starts_with('['))
            yaml_aliases(value,"uses:yaml:"+file.path+":"+std::to_string(doc)+":",id,lines,out);
        if (value.starts_with('&') || value.starts_with('*')) {
            size_t n=1;
            while (n<value.size() && word(value[n])) ++n;
            auto label=value.substr(1,n-1);
            auto tail=trim(value.substr(n));
            if (tail.starts_with('|') || tail.starts_with('>')) block=indent;
            if (!label.empty() && label.size()<=256) {
                auto ref="uses:yaml:"+file.path+":"+std::to_string(doc)+":"+String(label);
                if (value.front()=='&') out.define(id,ref);
                else out.use(id,lines.location(label),label,ref);
            }
        }
        if (value.empty() || value.starts_with('#') || value.starts_with('&'))
            stack.push_back({indent,id,std::move(path)});
    }
}

// Track array and multiline-string continuations so key-shaped data remains private.
static void toml(const File& file,Output& out) {
    Lines lines(file.text);
    String section;
    Id owner=missing;
    View end;
    int depth=0;
    while (!lines.rest.empty()) {
        auto line=trim(lines.next());
        if (!end.empty()) {
            if (line.find(end)!=View::npos) end={};
            continue;
        }
        if (line.empty() || line.front()=='#') continue;
        if (!depth && line.starts_with('[')) {
            bool array=line.starts_with("[[");
            size_t width=array?2:1;
            auto close=line.find(array?"]]":"]",width);
            if (close==View::npos) throw Invalid{};
            View name=key_name(line.substr(width,close-width));
            if (name.empty()) { owner=missing; section.clear(); continue; }
            section=name;
            owner=out.node(lines.location(name),name,array?"toml-array":"toml-table");
            continue;
        }
        if (!depth) {
            auto eq=line.find('=');
            if (eq==View::npos) continue;
            auto key=key_name(line.substr(0,eq));
            line=trim(line.substr(eq+1));
            if (!key.empty()) {
                auto pos=lines.location(key);
                auto id=out.node(pos,key,"toml-key",section.empty()?String(key):section+"."+String(key));
                out.child(owner,id,pos,key);
            }
        }
        char quote=0;
        for (size_t i=0;i<line.size();++i) {
            char c=line[i];
            if (quote) {
                if (quote=='"' && c=='\\') ++i;
                else if (quote==c) quote=0;
            } else if (c=='#') break;
            else if (c=='"' || c==39) {
                if (i+2<line.size() && line[i+1]==c && line[i+2]==c) {
                    auto delimiter=line.substr(i,3);
                    auto close=line.find(delimiter,i+3);
                    if (close==View::npos) { end=delimiter; break; }
                    i=close+2;
                } else quote=c;
            } else if (c=='[' || c=='{') ++depth;
            else if ((c==']' || c=='}') && depth>0) --depth;
        }
    }
}

}


namespace ct {
Facts scan_document(const File& file) {
    auto kind=document_provider(file.path);
    if (kind=="native-regex") return documents::regex_pattern(file,"pcre",{},false);
    symbols::Output out(file,kind);
    try {
        if (kind=="native-toml") documents::toml(file,out);
        else if (kind=="native-yaml") documents::yaml(file,out);
        else if (kind=="native-markdown") documents::markdown(file,out);
        else if (kind=="native-cairo") documents::cairo(file,out);
        else if (kind=="native-tact" || kind=="native-func") documents::ton(file,out,kind);
        else if (kind=="native-evm-abi" || kind=="native-evm-bytecode") documents::evm(file,out,kind);
        else if (kind=="native-solidity" || kind=="native-vyper" || kind=="native-move")
            documents::contracts(file,out,kind);
        else if (kind=="native-lean" || kind=="native-agda" || kind=="native-idris")
            documents::proof_language(file,out);
        else if (kind=="native-rattle") documents::rattle(file,out);
        else if (kind=="native-antt") documents::antt(file,out);
        else if (kind=="native-tex") documents::tex(file,out);
        else if (kind=="native-bibtex") documents::bibtex(file,out);
        else if (kind=="native-ant") documents::ant(file,out);
        else if (kind=="native-antlr" || kind=="native-bison") documents::grammar(file,out,kind=="native-antlr");
        else if (kind=="native-typst" || kind=="native-asciidoc" || kind=="native-rst" || kind=="native-org")
            documents::tech_docs(file,out,kind);
        else if (kind=="native-flex" || kind=="native-peg" || kind=="native-lark" || kind=="native-ebnf")
            documents::grammar_formats(file,out,kind);
        else if (kind=="native-xslt" || kind=="native-xpath" || kind=="native-xquery")
            documents::xml_queries(file,out,kind);
        else documents::helm(file,out);
        return out.finish();
    } catch (const SourceFailure& error) {
        return error.rejected();
    } catch (const symbols::Invalid&) {
        Facts failed;
        failed.errors=1;
        return failed;
    }
}
}
