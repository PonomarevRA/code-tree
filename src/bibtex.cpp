#include "document_scope.hpp"

namespace ct::documents {
namespace {
// Only field names and entry types are folded. Preserve citation keys.
String bib_word(View text) {
    String folded;
    for (char c:text) folded+=c>='A' && c<='Z'?char(c+32):c;
    return folded;
}

// A delimiter inside a quoted or nested value is part of the value.
// Read only literal crossref fields, leaving other field contents out of facts.
void entry(View& input,char close,Id id,Lines& lines,Scope& scope) {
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
        if (id!=missing) {
            auto field=trim(input.substr(start,i-start));
            auto eq=field.find('=');
            if (eq<32 && bib_word(trim(field.substr(0,eq)))=="crossref") {
                auto value=trim(field.substr(eq+1));
                if (value.size()>2 && ((value.front()=='{' && value.back()=='}') ||
                                       (value.front()=='"' && value.back()=='"'))) {
                    auto key=value.substr(1,value.size()-2);
                    if (key.find_first_of("{}\"#")==View::npos)
                        scope.use(id,lines.location(key),key,"tex-bib","links");
                }
            }
        }
        if (c==close) { input.remove_prefix(i+1); return; }
        start=i+1;
    }
    throw Invalid{};
}
}

// An entry key precedes the first comma. Directives never define publications.
void bibtex(const File& file,Output& out) {
    Lines lines(file.text);
    Scope scope(out,file.path);
    auto root=page(out,file,"bib-file");
    View input=file.text;
    while (!input.empty()) {
        auto at=input.find('@');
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
                scope.define(id,"tex-bib",key);
            }
        }
        entry(input,close,id,lines,scope);
    }
    scope.finish();
}
}
