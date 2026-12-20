#include "document_scope.hpp"

namespace ct::documents {
namespace {
// Recognize control words and swallow both bytes of escaped punctuation.
bool letter(char c) {
    return (c>='a' && c<='z') || (c>='A' && c<='Z') || c=='@';
}

class TeX {
    const File& file;
    Output& out;
    Lines lines;
    Scope names;
    View text;
    size_t i=0;
    Id root;
    std::vector<std::pair<int,Id>> outline;

    Id owner() const { return outline.empty()?root:outline.back().second; }

    // TeX discards the newline after a comment, even before an argument.
    void spaces() {
        while (i<text.size()) {
            if (space(text[i])) ++i;
            else if (text[i]=='%') i=text.find('\n',i);
            else break;
        }
    }

    // Consume one balanced argument. Skip escaped delimiters and nested groups.
    View group(char open='{') {
        spaces();
        if (i>=text.size() || text[i]!=open) return {};
        size_t start=++i;
        unsigned depth=0;
        while (i<text.size()) {
            char c=text[i++];
            if (c=='\\') { if (i<text.size()) ++i; }
            else if (c=='%') skip_comment();
            else if (c=='}' && !depth && open=='{') return trim(text.substr(start,i-start-1));
            else if (c==']' && !depth && open=='[') return trim(text.substr(start,i-start-1));
            else if (c=='{') ++depth;
            else if (c=='}' && depth) --depth;
        }
        throw Invalid{};
    }

    void skip_comment() { i=text.find('\n',i); }

    // Unknown commands remain ordinary text except for their control word.
    View control() {
        auto start=i;
        while (i<text.size() && letter(text[i])) ++i;
        if (i==start && i<text.size()) ++i;
        return text.substr(start,i-start);
    }

    // A command can take two optional citation notes or a starred variant.
    void options() {
        if (i<text.size() && text[i]=='*') ++i;
        group('[');
        group('[');
    }

    // Only literal keys and names have a stable meaning before macro expansion.
    void declare(View name,View kind,View domain) {
        if (name.empty() || name.size()>1024 || name.find_first_of("\\{}#%")!=View::npos) return;
        auto pos=lines.location(name);
        Id id=out.node(pos,name,kind);
        out.child(owner(),id,pos,name);
        names.define(id,domain,name);
    }

    // TeX permits \def\name and \newcommand{\name}. Skip the replacement
    // text so examples and deferred labels never become active declarations.
    void macro(View cmd) {
        if (i<text.size() && text[i]=='*') ++i;
        spaces();
        View name;
        if (i<text.size() && text[i]=='\\') { ++i; name=control(); }
        else {
            name=group();
            if (!name.starts_with('\\')) return;
            name.remove_prefix(1);
        }
        declare(name,"tex-macro","tex-cmd");
        if (cmd=="def" || cmd=="gdef") {
            while (i<text.size() && (text[i]=='#' || (text[i]>='0' && text[i]<='9'))) ++i;
        } else options();
        group();
    }

    // Form the section tree without requiring intermediate heading levels.
    void heading(int level) {
        options();
        auto title=group();
        if (title.empty() || title.size()>1024) return;
        while (!outline.empty() && outline.back().first>=level) outline.pop_back();
        auto pos=lines.location(title);
        Id id=out.node(pos,title,"tex-section");
        out.child(owner(),id,pos,title);
        outline.emplace_back(level,id);
    }

    // No installed package search. Missing standard classes and packages
    // do not create unresolved calls for projects that omit the TeX distribution.
    void include(View name,View suffix,bool optional) {
        auto path=relative_file(file.path,name,suffix);
        if (path.empty()) return;
        auto key="includes:doc:"+path;
        if (optional) {
            Writer keys;
            keys.data="doc:";
            keys.text("includes?");
            keys.text(key);
            out.dependency(key);
            out.reference(owner(),lines.location(name),name,keys.data);
        } else out.use(owner(),lines.location(name),name,key);
        names.add(path);
    }

    // Keep individual source positions for comma-separated citation lists.
    void list(View cmd) {
        options();
        auto values=group();
        if (values.empty() && cmd=="input" && i<text.size()) {
            auto start=i;
            while (i<text.size() && !space(text[i]) && text[i]!='%' && text[i]!='\\') ++i;
            values=text.substr(start,i-start);
        }
        while (!values.empty()) {
            auto end=values.find(',');
            auto item=trim(values.substr(0,end));
            if (!item.empty() && item.size()<=1024 && item.find_first_of("\\{}#%")==View::npos) {
                if (cmd=="input" || cmd=="include" || cmd=="subfile") include(item,".tex",false);
                else if (cmd=="usepackage" || cmd=="RequirePackage") include(item,".sty",true);
                else if (cmd=="documentclass" || cmd=="LoadClass") include(item,".cls",true);
                else if (cmd=="bibliography" || cmd=="addbibresource") include(item,".bib",false);
                else if (item!="*") {
                    bool citation=cmd.ends_with("cite") || cmd=="citep" || cmd=="citet";
                    names.use(owner(),lines.location(item),item,citation?"tex-bib":"tex-label","links");
                }
            }
            if (end==View::npos) break;
            values.remove_prefix(end+1);
        }
    }

    // Literal environments can contain arbitrary examples of active TeX.
    void environment() {
        auto name=group();
        if (name=="verbatim" || name=="verbatim*" || name=="lstlisting" || name=="minted" || name=="comment") {
            String end="\\end{"+String(name)+"}";
            i=text.find(end,i);
            if (i==View::npos) throw Invalid{};
            i+=end.size();
        } else if (!name.empty()) names.use(owner(),lines.location(name),name,"tex-env","uses?");
    }

    // Skip inline literal material up to its user-selected delimiter.
    void verb() {
        if (i<text.size() && text[i]=='*') ++i;
        if (i>=text.size()) throw Invalid{};
        char delimiter=text[i++];
        while (i<text.size() && text[i]!='\n' && text[i]!=delimiter) ++i;
        if (i>=text.size() || text[i]!=delimiter) throw Invalid{};
        ++i;
    }

    void command(View cmd) {
        static constexpr View levels[]={"part","chapter","section","subsection","subsubsection","paragraph","subparagraph"};
        for (int level=0;level<7;++level) if (cmd==levels[level]) return heading(level);
        if (cmd=="verb") verb();
        else if (cmd=="begin") environment();
        else if (cmd=="end") { if (group()=="document") i=text.size(); }
        else if (cmd=="label") declare(group(),"tex-label","tex-label");
        else if (cmd=="bibitem") { group('['); declare(group(),"bib-entry","tex-bib"); }
        else if (cmd=="newcommand" || cmd=="renewcommand" || cmd=="providecommand" ||
                 cmd=="DeclareRobustCommand" || cmd=="def" || cmd=="gdef") macro(cmd);
        else if (cmd=="newenvironment" || cmd=="renewenvironment") {
            declare(group(),"tex-environment","tex-env");
            options();
            group();
            group();
        } else if (cmd=="input" || cmd=="include" || cmd=="subfile" || cmd=="usepackage" ||
                   cmd=="RequirePackage" || cmd=="documentclass" || cmd=="LoadClass" ||
                   cmd=="bibliography" || cmd=="addbibresource" || cmd=="ref" || cmd=="pageref" ||
                   cmd=="eqref" || cmd=="autoref" || cmd=="cref" || cmd=="Cref" || cmd=="cite" ||
                   cmd=="citep" || cmd=="citet" || cmd=="parencite" || cmd=="textcite" ||
                   cmd=="autocite" || cmd=="nocite") list(cmd);
        else if (!cmd.empty() && letter(cmd.front()))
            names.use(owner(),lines.location(cmd),cmd,"tex-cmd","uses?");
    }

public:
    TeX(const File& f,Output& o):file(f),out(o),lines(f.text),names(o,f.path),
        text(f.text),root(page(o,f,"tex-file")) {}

    // No expansion, file access or execution. References bind after discovery.
    void run() {
        while (i<text.size()) {
            char c=text[i++];
            if (c=='%') skip_comment();
            else if (c=='\\') command(control());
        }
        names.finish();
    }
};
}

void tex(const File& file,Output& out) { TeX(file,out).run(); }
}
