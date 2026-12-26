#pragma once
#include "symbols.hpp"
#include <filesystem>

namespace ct::documents {
using namespace symbols;
namespace fs=std::filesystem;
// All spans borrow the current file. Convert increasing byte offsets into
// graph coordinates without rescanning a long line on each lookup.
class Lines {
    View text;
    size_t at=0;
    Pos point{1,1};
public:
    View rest;
    explicit Lines(View body):text(body),rest(body) {}
    View next() {
        auto n=rest.find('\n');
        auto value=rest.substr(0,n);
        rest.remove_prefix(n==View::npos?rest.size():n+1);
        return value;
    }
    Pos location(View span) {
        auto target=size_t(span.data()-text.data());
        if (target<at || target>text.size()) throw Invalid{};
        while (at<target) {
            unsigned char c=text[at++];
            if (c=='\n') { ++point.line; point.column=1; }
            else if ((c&192)!=128) point.column+=1+(c>=240);
        }
        return point;
    }
};

inline bool word(unsigned char c) {
    return (c>='a' && c<='z') || (c>='A' && c<='Z') || (c>='0' && c<='9') || c>=128 || c=='_' || c=='-';
}

inline String chart_root(View path) {
    auto index=path.rfind("/templates/");
    if (index!=View::npos) return String(path.substr(0,index+1));
    if (path.starts_with("templates/")) return {};
    return String(path.substr(0,path.rfind('/')+1));
}

void tech_docs(const File& file,Output& out,View provider);
void grammar_formats(const File& file,Output& out,View provider);
void xml_queries(const File& file,Output& out,View provider);
void cairo(const File& file,Output& out);
void ton(const File& file,Output& out,View provider);
void evm(const File& file,Output& out,View provider);
void contracts(const File& file,Output& out,View provider);
void rattle(const File& file,Output& out);
void proof_language(const File& file,Output& out);
void antt(const File& file,Output& out);
void tex(const File& file,Output& out);
void bibtex(const File& file,Output& out);
void ant(const File& file,Output& out);
void grammar(const File& file,Output& out,bool antlr);
void markdown(const File& file,Output& out);
void helm(const File& file,Output& out);
}
