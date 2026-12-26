#pragma once
#include "outline.hpp"

namespace ct::documents::tech {
class Typst {
    Outline& doc;
    size_t comments=0,code=0;

    // Typst references can contain dots internally. Sentence punctuation
    // after a reference must not change the identity of its target.
    static View label(View text) {
        size_t length=0;
        while (length<text.size()) {
            char c=text[length];
            if (!word(c) && c!=':' && c!='.') break;
            ++length;
        }
        while (length && (text[length-1]=='.' || text[length-1]==':')) --length;
        return text.substr(0,length);
    }

    // Quotes in code expressions can contain comment delimiters or labels.
    static size_t string_end(View line,size_t start) {
        for (size_t i=start+1;i<line.size();++i) {
            if (line[i]=='\\') ++i;
            else if (line[i]=='"') return i+1;
        }
        return line.size();
    }
    // Accept a quoted path or tuple of literal paths. Do not expose the
    // first string of a computed path as an independent bibliography.
    void bibliography(View argument) {
        auto paths=trim(argument);
        bool tuple=paths.starts_with('(');
        if (tuple) paths=trim(paths.substr(1));
        std::vector<View> files;
        while (paths.starts_with('"')) {
            auto name=literal(paths);
            if (name.empty() || name.find('\\')!=View::npos) return;
            files.push_back(name);
            paths=trim(paths.substr(name.size()+2));
            if (!tuple || !paths.starts_with(',')) break;
            paths=trim(paths.substr(1));
        }
        if (tuple) {
            if (!paths.starts_with(')')) return;
            paths=trim(paths.substr(1));
        }
        if (!paths.starts_with(')') && !paths.starts_with(',')) return;
        for (auto name:files) doc.bibliography(name);
    }

public:
    explicit Typst(Outline& outline):doc(outline) {}

    // Raw text uses equal-sized runs of backticks. Block comments nest.
    void scan(View line) {
        size_t i=0;
        bool expression=false;
        while (i<line.size()) {
            auto tail=line.substr(i);
            if (code) {
                if (tail.front()!='`') { ++i; continue; }
                auto width=std::min(tail.find_first_not_of('`'),tail.size());
                if (width==code) code=0;
                i+=width;
                continue;
            }
            if (tail.starts_with("/*")) { ++comments; i+=2; continue; }
            if (comments) {
                if (tail.starts_with("*/")) { --comments; i+=2; }
                else ++i;
                continue;
            }
            if (tail.starts_with("//")) return;
            if (tail.front()=='`') {
                code=std::min(tail.find_first_not_of('`'),tail.size());
                i+=code;
                continue;
            }
            if (tail.front()=='\\') { i+=2; continue; }
            if (!i && tail.front()=='=') {
                auto level=line.find_first_not_of('=');
                if (level!=View::npos && space(line[level])) {
                    auto title=line.substr(level);
                    auto end=std::min(title.find("//"),title.find("/*"));
                    auto left=title.find('<');
                    if (left<end) {
                        auto name=label(title.substr(left+1));
                        if (!name.empty() && title.substr(left+name.size()+1).starts_with('>')) end=left;
                    }
                    doc.heading(level,title.substr(0,end));
                    i=level;
                    continue;
                }
            }
            if (tail.front()=='#') {
                expression=true;
                constexpr View bib="#bibliography(";
                if (tail.starts_with(bib)) bibliography(tail.substr(bib.size()));
                if (tail.starts_with("#include") || tail.starts_with("#import")) {
                    bool include=tail.starts_with("#include");
                    auto name=literal(tail.substr(include?8:7));
                    if (!name.empty() && name.front()!='@') doc.include(name,include);
                }
            }
            if (expression && tail.front()=='"') { i=string_end(line,i); continue; }
            if (tail.front()=='@' && (!i || !word(line[i-1]))) {
                auto name=label(tail.substr(1));
                doc.reference(name,"typst-ref");
                i+=1+name.size();
                continue;
            }
            if (tail.front()=='<') {
                auto name=label(tail.substr(1));
                if (!name.empty() && tail.substr(1+name.size()).starts_with('>')) {
                    auto prefix=trim(line.substr(0,i));
                    if (prefix.ends_with("#link(") || prefix.ends_with("#ref(")) doc.reference(name,"typst");
                    else if (prefix.ends_with("#cite(")) doc.reference(name,"bib");
                    else doc.anchor(name);
                    i+=2+name.size();
                    continue;
                }
            }
            ++i;
        }
    }
};
}
