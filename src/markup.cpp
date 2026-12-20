// Lexical HTML -> CSS usage. Neither URLs nor scripts are opened or executed.
#include "facts.hpp"
#include "wire.hpp"
#include <algorithm>
#include <filesystem>
#include <set>
#include <unordered_set>

namespace ct::markup {
using View=std::string_view;
using String=std::string;
struct Invalid {};
struct Position { Id line=1,column=1; };

static char lower(char c) { return c>='A' && c<='Z' ? c-'A'+'a' : c; }
static bool space(char c) { return c==' ' || c=='\n' || c=='\r' || c=='\t' || c=='\f'; }
static bool letter(unsigned char c) {
    return (c>='a' && c<='z') || (c>='A' && c<='Z') || c=='_' || c>=128;
}
static bool part(char c) { return letter(c) || (c>='0' && c<='9') || c=='-'; }

// Tag and attribute names are ASCII-insensitive. Class and ID spelling is exact.
static bool matches(View a,View b) {
    return a.size()==b.size() && std::equal(a.begin(),a.end(),b.begin(),
        [](char x,char y) { return lower(x)==lower(y); });
}

class Cursor {
protected:
    View text;
    size_t pos=0;
    Position location;
    explicit Cursor(View input):text(input) {}
    char ch(size_t n=0) const { return pos+n<text.size() ? text[pos+n] : '\0'; }
    bool starts(View marker) const { return text.substr(pos).starts_with(marker); }

    // The transport validates UTF-8. Positions count UTF-16 units, including
    // supplementary characters and CRLF in skipped comments or literals.
    void step() {
        if (!ch()) throw Invalid{};
        unsigned char c=text[pos++];
        if (c=='\r' || c=='\n') {
            if (c=='\r' && ch()=='\n') ++pos;
            ++location.line;
            location.column=1;
        } else if ((c&192)!=128) location.column+=1+(c>=240);
    }
    void skip(size_t n) { while (n--) step(); }
    void blanks() { while (space(ch())) step(); }
    void through(View end) {
        while (!starts(end)) step();
        skip(end.size());
    }
};

// Keep the shared facts format, with distinct lookup keys per sheet and marker.
// A budget bounds expansion when many elements reference many linked sheets.
class Output {
    const File& file;
    Facts facts;
    Writer defs,refs;
    std::set<String> provides,needs;
    size_t budget=32*1024*1024;
public:
    explicit Output(const File& f):file(f) {}
    void charge(size_t cost) {
        if (cost>budget) throw Invalid{};
        budget-=cost;
    }
    Id node(Position p,View name,View kind) {
        charge(128+file.path.size()+2*name.size());
        Id id=Id(facts.nodes.size());
        facts.nodes.push_back({file.path,p.line,p.column,String(name),String(kind),String(name),"native-markup"});
        return id;
    }
    // Coalesce repeated CSS rules at the first occurrence of a selector name.
    void define(Position p,View selector) {
        String key="uses:css:"+file.path+":"+String(selector);
        if (!provides.insert(key).second) return;
        charge(key.size()*2+32);
        defs.number(node(p,selector,selector.front()=='.' ? "css-class" : "css-id"));
        defs.text(key);
        defs.number(0);
        defs.number(0);
    }
    // Preserve the lookup even if the external file arrives in a later delta.
    void use(Id caller,Position p,const String& selector,const String& sheet) {
        charge(sheet.size()*2+selector.size()*3+64);
        String key="uses:css:"+sheet+":"+selector;
        needs.insert(key);
        refs.number(caller);
        refs.number(p.line);
        refs.number(p.column);
        refs.text(selector);
        refs.text(key);
        refs.number(0);
    }
    Facts finish() {
        facts.provides.assign(provides.begin(),provides.end());
        facts.requires_keys.assign(needs.begin(),needs.end());
        facts.declarations=std::move(defs.data);
        facts.references=std::move(refs.data);
        return std::move(facts);
    }
};

class Html final : public Cursor {
    struct Usage { Id caller; Position location; String selector; };
    Output& out;
    std::filesystem::path directory;
    std::set<String> sheets;
    std::vector<Usage> sites;
    bool base=false;

    // Resolve literal relative paths only. Query strings and fragments are
    // irrelevant to file identity and must never enter the fact cache.
    void link(View rel,View href) {
        bool stylesheet=false;
        for (size_t i=0;i<rel.size();) {
            while (i<rel.size() && space(rel[i])) ++i;
            size_t begin=i;
            while (i<rel.size() && !space(rel[i])) ++i;
            stylesheet|=matches(rel.substr(begin,i-begin),"stylesheet");
        }
        href=href.substr(0,href.find_first_of("?#"));
        if (!stylesheet || !href.ends_with(".css") || href.starts_with("/") || href.size()>4096 ||
            href.find_first_of(":\\%{}&$")!=View::npos) return;
        auto sheet=(directory/href).lexically_normal().generic_string();
        if (sheet.starts_with("../") || !sheet.ends_with(".css")) return;
        if (sheets.insert(sheet).second) out.charge(sheet.size()+48);
    }

    // Script and raw-text contents are opaque, even when they look like tags.
    void raw_text(View tag) {
        while (ch()) {
            size_t end=2+tag.size();
            if (starts("</") && matches(text.substr(pos+2,tag.size()),tag) &&
                (ch(end)=='>' || ch(end)=='/' || space(ch(end)))) {
                through(">");
                return;
            }
            step();
        }
    }

    // Parse one attribute. Quoted values may contain '>' and newlines.
    View value(char quote) {
        size_t start=pos;
        if (quote) {
            while (ch()!=quote) step();
        } else {
            while (ch() && ch()!='>' && !space(ch())) step();
        }
        auto result=text.substr(start,pos-start);
        if (quote) step();
        return result;
    }

    // Skip invalid compound IDs instead of treating each word as a distinct ID.
    void identifier(View tag,Position tag_location,Id& caller,char quote) {
        Position p=location;
        View name=value(quote);
        if (name.empty() || name.size()>1024 || (!letter(name.front()) && name.front()!='-') ||
            !std::all_of(name.begin(),name.end(),part)) return;
        if (caller==UINT32_MAX) caller=out.node(tag_location,tag,"element");
        out.charge(name.size()+64);
        sites.push_back({caller,p,"#"+String(name)});
    }

    // A repeated class on one element yields only one use of each linked definition.
    void selectors(View tag,Position tag_location,Id& caller,char quote) {
        std::unordered_set<View> seen;
        while (ch() && ch()!=quote && (quote || ch()!='>')) {
            if (space(ch())) {
                if (!quote) break;
                step();
                continue;
            }
            size_t begin=pos;
            Position p=location;
            bool plain=letter(ch()) || ch()=='-';
            while (ch() && ch()!=quote && (quote || ch()!='>') && !space(ch())) {
                plain&=part(ch());
                step();
            }
            auto name=text.substr(begin,pos-begin);
            if (!plain || name.size()>1024 || !seen.insert(name).second) continue;
            if (caller==UINT32_MAX) caller=out.node(tag_location,tag,"element");
            out.charge(name.size()+64);
            sites.push_back({caller,p,"."+String(name)});
        }
        if (quote) step();
    }

    // Collect all links before resolving uses so DOM order does not affect binding.
    void element() {
        step();
        if (!letter(ch())) {
            if (ch()=='/' || ch()=='!' || ch()=='?') through(">");
            return;
        }
        Position p=location;
        size_t start=pos;
        while (part(ch()) || ch()==':') step();
        View tag=text.substr(start,pos-start);
        if (tag.size()>512) throw Invalid{};
        Id caller=UINT32_MAX;
        View href,rel;
        bool id=false,classes=false;
        bool is_link=matches(tag,"link");
        while (ch()!='>') {
            if (space(ch()) || ch()=='/') { step(); continue; }
            size_t begin=pos;
            while (ch() && !space(ch()) && ch()!='=' && ch()!='>' && ch()!='/') step();
            if (begin==pos) throw Invalid{};
            View key=text.substr(begin,pos-begin);
            blanks();
            if (ch()!='=') continue;
            step();
            blanks();
            char quote=ch()=='\'' || ch()=='"' ? ch() : 0;
            if (quote) step();
            if (!is_link && matches(key,"class") && !classes) {
                selectors(tag,p,caller,quote);
                classes=true;
            } else if (!is_link && matches(key,"id") && !id) {
                identifier(tag,p,caller,quote);
                id=true;
            } else {
                auto attr=value(quote);
                if (matches(key,"href")) href=attr;
                if (matches(key,"rel")) rel=attr;
            }
        }
        step();
        if (is_link) link(rel,href);
        if (matches(tag,"base") && !href.empty()) base=true;
        if (matches(tag,"script") || matches(tag,"style") || matches(tag,"textarea") ||
            matches(tag,"title") || matches(tag,"iframe") || matches(tag,"xmp")) raw_text(tag);
    }
public:
    Html(const File& f,Output& o):Cursor(f.text),out(o),directory(std::filesystem::path(f.path).parent_path()) {}

    // A base URL changes path resolution. Abstain if one is present.
    void run() {
        while (pos<text.size()) {
            if (starts("<!--")) { skip(4); through("-->"); }
            else if (ch()=='<') element();
            else step();
        }
        if (!base) for (const auto& site:sites)
            for (const auto& sheet:sheets) out.use(site.caller,site.location,site.selector,sheet);
    }
};

class Css final : public Cursor {
    Output& out;
    struct Selector { Position location; View name; };
    std::vector<Selector> pending;

    // Skip escaped quotes, comments and strings before looking at delimiters.
    bool opaque() {
        if (starts("/*")) { skip(2); through("*/"); return true; }
        if (ch()=='\\') { skip(2); return true; }
        if (ch()!='"' && ch()!='\'') return false;
        char quote=ch();
        step();
        while (ch()!=quote) {
            if (ch()=='\\') step();
            step();
        }
        step();
        return true;
    }

    // Skip attribute predicates, pseudo-class arguments and declaration bodies.
    // In particular a hexadecimal color in a property is never an ID selector.
    void balanced(char left,char right) {
        size_t depth=1;
        step();
        while (depth) {
            if (opaque()) continue;
            if (ch()==left) ++depth;
            if (ch()==right) --depth;
            step();
        }
    }

    // Keep a simple class/ID only after confirming this is a selector prelude.
    void selector() {
        auto p=location;
        size_t begin=pos;
        step();
        if (!letter(ch()) && ch()!='-') return;
        while (part(ch())) step();
        if (ch()=='\\' || pos-begin>1025) return;
        out.charge(sizeof(Selector));
        pending.push_back({p,text.substr(begin,pos-begin)});
    }
public:
    Css(const File& f,Output& o):Cursor(f.text),out(o) {}

    // Grouping at-rules may contain further selectors. Skip other at-rules as a unit.
    void run() {
        size_t groups=0;
        bool directive=false,group=false;
        while (pos<text.size()) {
            if (opaque()) continue;
            if (ch()=='[') balanced('[',']');
            else if (ch()=='(') balanced('(',')');
            else if (ch()=='@') {
                directive=true;
                step();
                size_t begin=pos;
                while (part(ch())) step();
                View name=text.substr(begin,pos-begin);
                group=matches(name,"media") || matches(name,"supports") || matches(name,"layer") ||
                      matches(name,"container") || matches(name,"scope");
            } else if (ch()=='{') {
                if (!directive) for (auto& s:pending) out.define(s.location,s.name);
                if (directive && group) { ++groups; step(); }
                else balanced('{','}');
                pending.clear();
                directive=group=false;
            } else if (ch()==';' || ch()=='}') {
                if (ch()=='}') {
                    if (!groups) throw Invalid{};
                    --groups;
                }
                pending.clear();
                directive=group=false;
                step();
            } else if (!directive && (ch()=='.' || ch()=='#')) selector();
            else step();
        }
        if (groups) throw Invalid{};
    }
};
}

namespace ct {
// HTML documents and stylesheets share the resolver namespace.
std::string markup_provider(std::string_view path) {
    if (path.ends_with(".html") || path.ends_with(".htm") || path.ends_with(".css")) return "native-markup";
    return {};
}

// Never retain partial facts from broken comments, quotes or resource-limited input.
Facts scan_markup(const File& file) {
    if (markup_provider(file.path).empty()) throw std::invalid_argument("unsupported markup");
    try {
        markup::Output out(file);
        if (file.path.ends_with(".css")) markup::Css(file,out).run();
        else markup::Html(file,out).run();
        return out.finish();
    } catch (const markup::Invalid&) {
        Facts result;
        result.errors=1;
        return result;
    }
}
}
