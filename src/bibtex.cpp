#include "scientific_scope.hpp"

namespace ct::documents {
namespace {
// Only field names and entry types are folded. Preserve citation keys.
String bib_word(View text) {
    String folded;
    for (char c:text) folded+=c>='A' && c<='Z'?char(c+32):c;
    return folded;
}

// BibLaTeX xdata and related may carry lists. Concatenated strings or
// TeX commands do not denote literal keys, even if one piece matches.
void relation(View field,Id id,Lines& lines,Output& out) {
    auto eq=field.find('=');
    if (eq>=32) return;
    auto name=bib_word(trim(field.substr(0,eq)));
    bool list=name=="xdata" || name=="related" || name=="entryset";
    if (!list && name!="crossref" && name!="xref") return;
    auto value=trim(field.substr(eq+1));
    if (value.size()<3 || !((value.front()=='{' && value.back()=='}') ||
                            (value.front()=='"' && value.back()=='"'))) return;
    value=value.substr(1,value.size()-2);
    if (value.find_first_of("{}\"#\\")!=View::npos) return;
    while (!value.empty()) {
        auto comma=value.find(',');
        if (!list && comma!=View::npos) return;
        auto key=trim(value.substr(0,comma));
        if (!key.empty() && key.size()<=1024 && key.find_first_of(" \n\t\r")==View::npos)
            science::use(out,id,lines.location(key),key,"bib");
        if (comma==View::npos) return;
        value.remove_prefix(comma+1);
    }
}

// A delimiter inside a quoted or nested value is part of the value.
// Leave unrelated field contents out of the graph.
void entry(View& input,char close,Id id,Lines& lines,Output& out) {
    unsigned braces=0;
    bool quoted=false;
    size_t start=0;
    for (size_t i=0;i<input.size();++i) {
        char c=input[i];
        if (c=='\\') { ++i; continue; }
        if (c=='{') { ++braces; continue; }
        if (c=='}' && braces) { --braces; continue; }
        if (braces) continue;
        if (c=='"') quoted=!quoted;
        if (quoted || (c!=',' && c!=close)) continue;
        if (id!=missing) relation(trim(input.substr(start,i-start)),id,lines,out);
        if (c==close) { input.remove_prefix(i+1); return; }
        start=i+1;
    }
    throw Invalid{};
}
}

// An entry key precedes the first comma. Directives never define publications.
void bibtex(const File& file,Output& out) {
    Lines lines(file.text);
    auto root=page(out,file,"bib-file");
    science::start(out,root,file.path);
    View input=file.text;
    while (!input.empty()) {
        auto at=input.find_first_of("@%");
        if (at!=View::npos && input[at]=='%') {
            auto line=input.find('\n',at);
            if (line==View::npos) break;
            input.remove_prefix(line+1);
            continue;
        }
        if (at==View::npos) break;
        input.remove_prefix(at+1);
        size_t n=0;
        while (n<input.size() && word(input[n])) ++n;
        if (!n || n>128) continue;
        auto type=bib_word(input.substr(0,n));
        input.remove_prefix(n);
        while (!input.empty() && space(input.front())) input.remove_prefix(1);
        if (!input.starts_with('{') && !input.starts_with('(')) continue;
        char close=input.front()=='{'?'}':')';
        input.remove_prefix(1);
        Id id=missing;
        if (type!="string" && type!="comment" && type!="preamble") {
            auto end=input.find_first_of(",})");
            if (end==View::npos) throw Invalid{};
            auto key=trim(input.substr(0,end));
            if (!key.empty() && key.size()<=1024 && key.find_first_of(" \t\r\n{}\"")==View::npos) {
                auto pos=lines.location(key);
                id=out.node(pos,key,"bib-entry");
                out.child(root,id,pos,key);
                science::define(out,id,"bib",key);
            }
        }
        entry(input,close,id,lines,out);
    }
}
}
