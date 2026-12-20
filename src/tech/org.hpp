#pragma once
#include "outline.hpp"

namespace ct::documents::tech {
class Org {
    Outline& doc;
    View block;
    size_t comment=0;

    // Heading searches and custom IDs use different leading markers.
    static View unmark(View value) {
        if (value.starts_with('#') || value.starts_with('*')) value.remove_prefix(1);
        return value;
    }

    // A heading and a property may have identical spellings.
    static View domain(View value) {
        if (value.starts_with('*')) return "links:org-heading";
        if (value.starts_with('#')) return "links:org-id";
        return "links:tech";
    }

    // Ignore external protocols and arbitrary search expressions in files.
    void target(View value) {
        if (value.starts_with("file:")) {
            value.remove_prefix(5);
            auto end=value.find("::");
            if (end==View::npos) doc.link(value);
            else {
                auto part=value.substr(end+2);
                if (part.starts_with('*') || part.starts_with('#')) doc.link(value.substr(0,end),unmark(part),domain(part));
            }
        } else if (value.find_first_of(":/")==View::npos) doc.reference(unmark(value),domain(value));
    }

    // Suppress markup in verbatim/code spans and link descriptions.
    void inline_markup(View line) {
        for (size_t i=0;i<line.size();++i) {
            auto tail=line.substr(i);
            if (line[i]=='\\') { ++i; continue; }
            if ((line[i]=='~' || line[i]=='=') && (!i || space(line[i-1]))) {
                auto end=line.find(line[i],i+1);
                if (end!=View::npos) i=end;
                continue;
            }
            if (tail.starts_with("<<") || tail.starts_with("[[")) {
                bool link=tail.front()=='[';
                auto end=tail.find(link?"]]":">>",2);
                if (end==View::npos) break;
                auto part=tail.substr(2,end-2);
                if (link) target(part.substr(0,part.find("][")));
                else if (!part.starts_with('<')) doc.anchor(part);
                i+=end+1;
            }
        }
    }
public:
    explicit Org(Outline& outline):doc(outline) {}

    // A COMMENT subtree ends at the next heading of equal or shallower depth.
    void scan(View raw) {
        auto line=trim(raw);
        if (!block.empty()) {
            if (starts(line,"#+end_") && line.size()==block.size()+6 && starts(line.substr(6),block)) block={};
            return;
        }
        auto level=raw.find_first_not_of('*');
        if (level && level!=View::npos && space(raw[level])) {
            if (comment && level>comment) return;
            line=trim(raw.substr(level));
            comment=(line=="COMMENT" || line.starts_with("COMMENT "))?level:0;
            if (comment) return;
            doc.heading(level,line);
        } else if (comment) return;
        else if (starts(line,"#+begin_")) {
            auto name=line.substr(8);
            name=name.substr(0,name.find_first_of(" \t"));
            for (View kind:{"src","comment","example","export","verbatim"})
                if (name.size()==kind.size() && starts(name,kind)) block=kind;
            return;
        } else if (starts(line,"#+include:")) {
            auto name=literal(line.substr(10));
            auto end=name.find("::");
            if (end==View::npos) doc.include(name);
            else doc.include(name.substr(0,end),false);
            return;
        } else if (starts(line,"#+name:")) {
            doc.anchor(line.substr(7));
            return;
        } else if (starts(line,":custom_id:")) {
            doc.anchor(line.substr(11),true);
            return;
        } else if (line.starts_with('#') || line.starts_with(": ")) return;
        inline_markup(line);
    }
};
}
