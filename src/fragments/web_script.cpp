// Static structure only. Never resolve URLs, expand variables or run commands.
#include "fragments/parse.hpp"
#include <initializer_list>

namespace ct::fragments {
namespace {
using View=std::string_view;
struct Invalid {};

bool space(char c) { return c==' ' || c=='\t' || c=='\f' || c=='\r' || c=='\n'; }
bool letter(char c) { return (c>='a' && c<='z') || (c>='A' && c<='Z'); }
bool word(char c) { return letter(c) || c=='_' || (c>='0' && c<='9'); }
bool quote(char c) { return c=='\'' || c=='"'; }
char lower(char c) { return c>='A' && c<='Z' ? c-'A'+'a' : c; }

// Compare HTML names without normalizing the original spelling in facts.
bool same(View a,View b) {
    if (a.size()!=b.size()) return false;
    for (size_t i=0;i<a.size();++i)
        if (lower(a[i])!=lower(b[i])) return false;
    return true;
}

// All offsets advance through decoded bytes. No routine owns a copy of text.
struct Cursor {
    View text;
    size_t pos=0;
    char ch() const { return pos<text.size() ? text[pos] : '\0'; }
    bool starts(View s) const { return text.substr(pos).starts_with(s); }
    View slice(size_t start) const { return text.substr(start,pos-start); }
    void spaces() { while (space(ch())) ++pos; }

    // Require a complete delimiter or escape before moving to the next token.
    void skip(size_t count=1) {
        if (count>text.size()-pos) throw Invalid{};
        pos+=count;
    }

    // Ignore opaque regions, rejecting incomplete comment or string tails.
    void through(View end) {
        auto at=text.find(end,pos);
        if (at==View::npos) throw Invalid{};
        pos=at+end.size();
    }

    // A zero escape disables escaping, as in HTML attributes and shell single quotes.
    void quoted(char escape) {
        char end=text[pos++];
        while (ch()!=end) skip(escape && ch()==escape ? 2 : 1);
        ++pos;
    }

    // Read only the identifier syntax allowed at this site.
    View name(View extra={}) {
        size_t begin=pos;
        while (word(ch()) || extra.find(ch())!=View::npos) ++pos;
        return slice(begin);
    }
};

// Skip element contents that HTML treats as text even when they contain tags.
void raw_html(Cursor& c,View tag) {
    while (c.ch()) {
        if (c.starts("</") && same(c.text.substr(c.pos+2,tag.size()),tag)) {
            c.skip(tag.size()+2);
            if (c.ch()=='>' || space(c.ch())) {
                c.through(">");
                return;
            }
        } else ++c.pos;
    }
    throw Invalid{};
}

// Require explicit pairs in this fragment subset, except for void elements.
bool void_element(View tag) {
    for (View name:{"area","base","br","col","embed","hr","img","input","link",
                    "meta","param","source","track","wbr"})
        if (same(tag,name)) return true;
    return false;
}

// Collect start tags only. Keep attributes and all text content out of the graph.
void html(Cursor c,Writer& out) {
    std::vector<View> open;
    while (c.ch() && out.valid) {
        if (c.ch()!='<') { ++c.pos; continue; }
        if (c.starts("<!--")) { c.skip(4); c.through("-->"); continue; }
        ++c.pos;
        bool close=c.ch()=='/';
        if (close) ++c.pos;
        bool element=letter(c.ch());
        if (close && !element) throw Invalid{};
        if (!element && c.ch()!='!' && c.ch()!='?') continue;
        size_t begin=c.pos;
        View tag=c.name("-:");
        if (element && !space(c.ch()) && c.ch()!='>' && c.ch()!='/') throw Invalid{};
        while (c.ch()!='>') {
            if (quote(c.ch())) c.quoted(0);
            else if (c.ch()=='<') throw Invalid{};
            else c.skip();
        }
        ++c.pos;
        if (!element) continue;
        if (close) {
            if (open.empty() || !same(open.back(),tag)) throw Invalid{};
            open.pop_back();
            continue;
        }
        out.add("html:element",tag,begin);
        if (void_element(tag)) continue;
        bool raw=false;
        for (View name:{"script","style","title","textarea","iframe","xmp","noembed","noframes"})
            if (same(tag,name)) raw=true;
        if (raw) raw_html(c,tag);
        else if (c.text[c.pos-2]!='/') {
            if (open.size()>=64) throw Invalid{};
            open.push_back(tag);
        }
    }
    if (!open.empty()) throw Invalid{};
}

// Consume CSS strings and comments before interpreting punctuation.
bool css_opaque(Cursor& c) {
    if (c.starts("/*")) { c.skip(2); c.through("*/"); }
    else if (quote(c.ch())) c.quoted('\\');
    else if (c.ch()=='\\') c.skip(2);
    else return false;
    return true;
}

// Ignore attribute tests, pseudo-class arguments and function values such as url().
void css_group(Cursor& c) {
    char left=c.ch(),right=left=='(' ? ')' : ']';
    ++c.pos;
    size_t depth=1;
    while (depth) {
        if (css_opaque(c)) continue;
        if (c.ch()==left) ++depth;
        if (c.ch()==right) --depth;
        c.skip();
    }
}

// Read only declaration keys. A color, URL or custom value is never a selector.
void declarations(Cursor& c,Writer& out) {
    for (;;) {
        c.spaces();
        if (c.ch()=='}') { ++c.pos; return; }
        if (c.ch()==';') { ++c.pos; continue; }
        if (c.starts("/*")) { css_opaque(c); continue; }
        size_t begin=c.pos;
        View key=c.name("-");
        if (key.empty()) throw Invalid{};
        c.spaces();
        while (c.starts("/*")) { css_opaque(c); c.spaces(); }
        if (c.ch()!=':') throw Invalid{};
        ++c.pos;
        out.add("css:property",key,begin);
        while (c.ch()!=';' && c.ch()!='}') {
            if (css_opaque(c)) continue;
            if (c.ch()=='(' || c.ch()=='[') css_group(c);
            else if (c.ch()=='{') throw Invalid{};
            else c.skip();
        }
    }
}

// Grouping at-rules contain selectors. Other rules have a declaration body.
void css(Cursor c,Writer& out) {
    size_t groups=0;
    bool prelude=false,directive=false,group=false;
    while (c.ch()) {
        if (space(c.ch())) { ++c.pos; continue; }
        if (css_opaque(c)) continue;
        if (c.ch()=='}') {
            if (prelude || !groups) throw Invalid{};
            --groups;
            ++c.pos;
        } else if (c.ch()=='{') {
            if (!prelude) throw Invalid{};
            ++c.pos;
            if (group) ++groups;
            else declarations(c,out);
            prelude=directive=group=false;
        } else if (c.ch()==';') {
            if (!directive) throw Invalid{};
            prelude=directive=group=false;
            ++c.pos;
        } else if (c.ch()=='@' && !prelude) {
            ++c.pos;
            View rule=c.name("-");
            directive=prelude=true;
            group=same(rule,"media") || same(rule,"supports") || same(rule,"layer") ||
                  same(rule,"container") || same(rule,"scope") || same(rule,"keyframes");
        } else {
            size_t begin=c.pos;
            bool marker=c.ch()=='.' || c.ch()=='#';
            if (c.ch()=='(' || c.ch()=='[') css_group(c);
            else if (!directive && (marker || (!prelude && letter(c.ch())))) {
                if (marker) ++c.pos;
                if (c.name("-").empty() || c.ch()=='\\') throw Invalid{};
                out.add("css:selector",c.slice(begin),begin);
            } else ++c.pos;
            prelude=true;
        }
    }
    if (prelude || groups) throw Invalid{};
}

// Trim whitespace-control markers only at the start of a template directive.
void tag_start(Cursor& c) {
    if (c.ch()=='-' || c.ch()=='+') ++c.pos;
    c.spaces();
}

// Raw text and Liquid comments may contain incomplete or nested template samples.
void opaque_template(Cursor& c,View block) {
    size_t depth=1;
    while (depth) {
        c.through("{%");
        tag_start(c);
        View tag=c.name();
        if (tag==block && block=="comment") ++depth;
        if (tag.starts_with("end") && tag.substr(3)==block) --depth;
    }
    c.spaces();
    if (c.ch()=='-' || c.ch()=='+') ++c.pos;
    if (!c.starts("%}")) throw Invalid{};
    c.skip(2);
}

// Reject unmatched control blocks while leaving extension tags unclassified.
void template_block(View tag,std::vector<View>& open) {
    bool close=tag.starts_with("end");
    View block=close ? tag.substr(3) : tag;
    for (View name:{"if","for","unless","case","capture","macro","block","with","filter"}) {
        if (name!=block) continue;
        if (close) {
            if (open.empty() || open.back()!=block) throw Invalid{};
            open.pop_back();
        } else {
            if (open.size()>=64) throw Invalid{};
            open.push_back(block);
        }
        return;
    }
}

// Preserve only leading identifiers and filters. Quoted arguments and paths stay opaque.
void templates(Cursor c,Writer& out,bool liquid) {
    std::vector<View> open;
    while (c.ch() && out.valid) {
        if (c.starts("{#")) { c.skip(2); c.through("#}"); continue; }
        bool statement=c.starts("{%");
        if (!statement && !c.starts("{{")) { ++c.pos; continue; }
        c.skip(2);
        tag_start(c);
        if (statement && c.ch()=='#') { c.through("%}"); continue; }
        size_t begin=c.pos;
        View tag;
        if (statement) {
            tag=c.name();
            if (tag.empty()) throw Invalid{};
            template_block(tag,open);
            if (tag!="raw" && tag!="comment") out.add(liquid?"liquid:tag":"jinja:tag",tag,begin);
        } else if (letter(c.ch()) || c.ch()=='_') {
            View path=c.name(liquid ? ".-" : ".");
            if (liquid && path.ends_with("-") && c.starts("}}")) path.remove_suffix(1);
            out.add(liquid?"liquid:variable":"jinja:variable",path,begin);
        }
        View end=statement ? "%}" : "}}";
        while (!c.starts(end)) {
            if (quote(c.ch())) c.quoted('\\');
            else if (c.ch()=='|') {
                ++c.pos;
                c.spaces();
                size_t filter=c.pos;
                View name=c.name();
                if (name.empty()) throw Invalid{};
                out.add(liquid?"liquid:filter":"jinja:filter",name,filter);
            } else c.skip();
        }
        c.skip(2);
        if (tag=="raw" || tag=="comment") opaque_template(c,tag);
    }
    if (!open.empty()) throw Invalid{};
}

// Accept a bare executable name, excluding quoted words, assignments and paths.
bool command_name(View token) {
    if (token.empty() || (!letter(token.front()) && token.front()!='_')) return false;
    for (char ch:token) if (!word(ch) && ch!='-' && ch!='.') return false;
    return true;
}

// Double quotes allow nested interpreter expressions. Reject these before an
// inner quote can expose the remaining literal as an apparent command line.
void script_string(Cursor& c,bool ps,char escape) {
    if (c.ch()=='\'') { c.quoted(0); return; }
    ++c.pos;
    while (c.ch()!='"') {
        if (c.starts("$(") || (!ps && c.ch()=='`')) throw Invalid{};
        c.skip(c.ch()==escape ? 2 : 1);
    }
    ++c.pos;
}

// Keep separators inside arguments opaque. Heredoc contents and nested commands
// require a full interpreter grammar, so discard such fragments as a unit.
View script_word(Cursor& c,bool ps) {
    size_t begin=c.pos;
    char escape=ps ? '`' : '\\';
    while (c.ch() && !space(c.ch()) && c.ch()!=';' && c.ch()!='|' && c.ch()!='&') {
        if (c.starts("<<") || c.starts("$(") || (!ps && c.ch()=='`') ||
            (ps && (c.starts("@'") || c.starts("@\"")))) throw Invalid{};
        if (quote(c.ch())) script_string(c,ps,escape);
        else if (c.ch()==escape || c.starts(">&") || c.starts("<&")) c.skip(2);
        else ++c.pos;
    }
    return c.slice(begin);
}

// PowerShell block comments can nest, including inside a pipeline.
void ps_comment(Cursor& c) {
    size_t depth=1;
    c.skip(2);
    while (depth) {
        if (c.starts("<#")) { c.skip(2); ++depth; }
        else if (c.starts("#>")) { c.skip(2); --depth; }
        else c.skip();
    }
}

// Read command heads only. Never promote a quoted or computed command's arguments.
void script(Cursor c,Writer& out,bool ps) {
    bool head=true,needs_command=false;
    while (c.ch() && out.valid) {
        if (ps && c.starts("<#")) { ps_comment(c); continue; }
        if (c.ch()=='#') {
            while (c.ch() && c.ch()!='\n' && c.ch()!='\r') ++c.pos;
            continue;
        }
        if (c.ch()=='\n' || c.ch()=='\r' || c.ch()==';' || c.ch()=='|' || c.ch()=='&') {
            if (c.ch()=='|' || c.starts("&&")) needs_command=true;
            head=true;
            ++c.pos;
            continue;
        }
        if (space(c.ch())) { ++c.pos; continue; }
        size_t begin=c.pos;
        View token=script_word(c,ps);
        if (!head) continue;
        size_t eq=token.find('=');
        if (!ps && eq!=View::npos && command_name(token.substr(0,eq))) continue;
        head=needs_command=false;
        if (command_name(token)) out.add(ps?"powershell:command":"shell:command",token,begin);
    }
    if (needs_command) throw Invalid{};
}
}

// Parse the requested family only. Writer discards all rows on a late lexical error.
void parse_web_script(std::string_view language,std::string_view text,Writer& out) {
    try {
        if (text.find('\0')!=View::npos) throw Invalid{};
        Cursor cursor{text};
        if (language=="html") html(cursor,out);
        else if (language=="css") css(cursor,out);
        else if (language=="liquid" || language=="jinja") templates(cursor,out,language=="liquid");
        else if (language=="shell" || language=="powershell") script(cursor,out,language=="powershell");
        else out.invalid();
    } catch (const Invalid&) {
        out.invalid();
    }
}
}
