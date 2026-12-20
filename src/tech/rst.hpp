#pragma once
#include "outline.hpp"

namespace ct::documents::tech {
class Rst {
    Outline& doc;
    bool indented=false;
    size_t base=0;
    String styles;

    // Docutils assigns depths by order of first occurrence. Check the
    // punctuation run before using it as an underline.
    size_t depth(View rule) {
        if (rule.size()<2 || rule.find_first_not_of(rule.front())!=View::npos) return 0;
        if (View(R"(!"#$%&'()*+,-./:;<=>?@[\]^_{}~)").find(rule.front())==View::npos) return 0;
        auto index=styles.find(rule.front());
        if (index==String::npos) { styles+=rule.front(); return styles.size(); }
        return index+1;
    }

    // Sphinx document roles omit the .rst suffix. Embedded destinations
    // can instead specify a page, a page fragment or a named reference.
    void target(View text,View prefix,bool linked) {
        bool docRole=prefix.ends_with(":doc:");
        bool refRole=prefix.ends_with(":ref:");
        if (!docRole && !refRole && !linked) return;
        auto left=text.rfind('<');
        bool alias=left!=View::npos && text.ends_with('>');
        auto name=alias?text.substr(left+1,text.size()-left-2):text;
        if (docRole) doc.link(name,{},"links:tech",".rst");
        else if (refRole || !alias) doc.reference(name);
        else if (name.ends_with('_')) doc.reference(name.substr(0,name.size()-1));
        else if (name.starts_with('#')) doc.reference(name.substr(1));
        else {
            auto hash=name.find('#');
            doc.link(name.substr(0,hash),hash==View::npos?View{}:name.substr(hash+1));
        }
    }

    // Handle named references, inline aliases and Sphinx targets.
    // Double backticks are literal text even when they contain link syntax.
    void inline_markup(View line) {
        constexpr char tick='`';
        for (size_t i=0;i<line.size();++i) {
            if (line[i]=='\\') { ++i; continue; }
            if (line[i]==tick) {
                if (i+1<line.size() && line[i+1]==tick) {
                    auto end=line.find("``",i+2);
                    if (end==View::npos) break;
                    i=end+1;
                    continue;
                }
                auto end=line.find(tick,i+1);
                if (end==View::npos) break;
                bool linked=end+1<line.size() && line[end+1]=='_';
                target(line.substr(i+1,end-i-1),line.substr(0,i),linked);
                i=end+size_t(linked);
            } else if (line[i]=='_' && i && word(line[i-1]) &&
                       (i+1==line.size() || !word(line[i+1]))) {
                size_t start=i;
                while (start && word(line[start-1])) --start;
                if (line[i-1]!='_' && (start==0 || space(line[start-1]) || line[start-1]=='('))
                    doc.reference(line.substr(start,i-start));
            }
        }
    }
public:
    explicit Rst(Outline& outline):doc(outline) {}

    // After comments, literal blocks and directives, keep skipping blank
    // lines and the indented body until the first dedent.
    void scan(View raw,Lines& lines) {
        auto line=trim(raw);
        if (line.empty()) return;
        size_t indent=line.data()-raw.data();
        if (indented && indent>base) return;
        indented=false;
        if (line==".." || line.starts_with(".. ")) {
            auto arg=trim(line.substr(2));
            if (arg.starts_with('_') && arg.ends_with(':') && arg.size()>2)
                doc.anchor(arg.substr(1,arg.size()-2));
            else if (starts(arg,"include::")) doc.include(trim(arg.substr(9)));
            base=indent;
            indented=true;
            return;
        }
        if (!indent) {
            auto next=trim(lines.rest.substr(0,lines.rest.find('\n')));
            if (auto level=depth(next)) {
                doc.heading(level,line);
                lines.next();
            }
        }
        inline_markup(line);
        if (line.ends_with("::")) { indented=true; base=indent; }
    }
};
}
