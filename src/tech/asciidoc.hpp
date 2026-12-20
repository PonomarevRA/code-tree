#pragma once
#include "outline.hpp"

namespace ct::documents::tech {
class AsciiDoc {
    Outline& doc;
    View fence;

    // Permit both named fragments and relative file targets.
    void target(View name) {
        name=trim(name.substr(0,name.find(',')));
        auto hash=name.find('#');
        if (hash!=View::npos) doc.link(name.substr(0,hash),name.substr(hash+1));
        else if (name.ends_with(".adoc") || name.ends_with(".asciidoc") || name.ends_with(".asc")) doc.link(name);
        else if (name.find_first_of(":/{}")==View::npos) doc.reference(name);
    }

    // Skip inline code and escaped punctuation before expanding link syntax.
    void inline_markup(View line) {
        for (size_t i=0;i<line.size();++i) {
            auto tail=line.substr(i);
            if (line[i]=='\\') { ++i; continue; }
            if (line[i]=='`') {
                auto end=line.find('`',i+1);
                if (end==View::npos) break;
                i=end;
                continue;
            }
            if (tail.starts_with("<<") || tail.starts_with("[[")) {
                bool link=tail.starts_with("<<");
                auto end=tail.find(link?">>":"]]",2);
                if (end==View::npos) break;
                auto name=tail.substr(2,end-2);
                if (link) target(name);
                else doc.anchor(name.substr(0,name.find(',')));
                i+=end+1;
            } else if (tail.starts_with("xref:") || tail.starts_with("anchor:")) {
                bool link=tail.starts_with("xref:");
                size_t start=link?5:7;
                auto open=tail.find('[',start);
                if (open==View::npos) break;
                auto close=tail.find(']',open);
                if (close==View::npos) break;
                auto name=tail.substr(start,open-start);
                if (link) target(name);
                else doc.anchor(name);
                i+=close;
            }
        }
    }

    // Legacy documents use a second line near the display width of a title.
    // Do not swallow the start of a literal block following a style marker.
    static size_t underline(View line,View next) {
        if (line.empty() || line.front()=='[' || line.front()=='.' || next.size()<2) return 0;
        if (next.size()>line.size()+2 || line.size()>next.size()+2) return 0;
        auto kind=View("=-~^+").find(next.front());
        if (kind==View::npos || next.find_first_not_of(next.front())!=View::npos) return 0;
        return kind+1;
    }
public:
    explicit AsciiDoc(Outline& outline):doc(outline) {}

    // Do not treat source, literal, comment or passthrough bodies as prose.
    void scan(View raw,Lines& lines) {
        auto line=trim(raw);
        if (!fence.empty()) {
            if (line==fence) fence={};
            return;
        }
        if (line.empty() || space(raw.front())) return;
        if (line.size()>=4 && View("-./+").find(line.front())!=View::npos &&
            line.find_first_not_of(line.front())==View::npos) { fence=line; return; }
        if (line.starts_with("//")) return;
        if (line.starts_with("include::")) {
            auto end=line.find('[',9);
            if (end!=View::npos && line.ends_with(']')) doc.include(line.substr(9,end-9));
            return;
        }
        if (line.starts_with("[#") && line.ends_with(']')) {
            auto attr=line.substr(2,line.size()-3);
            doc.anchor(attr.substr(0,attr.find_first_of(".%, ")));
            return;
        }
        auto level=line.find_first_not_of('=');
        if (level && level!=View::npos && space(line[level])) {
            line=trim(line.substr(level));
            doc.heading(level,line);
        } else if (auto depth=underline(line,trim(lines.rest.substr(0,lines.rest.find('\n'))))) {
            doc.heading(depth,line);
            lines.next();
        }
        inline_markup(line);
    }
};
}
