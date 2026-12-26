#include "scientific_tex.hpp"

namespace ct::documents {
namespace {
using namespace tex_syntax;
// Recognize control words and swallow both bytes of escaped punctuation.
bool letter(char c) {
    return (c>='a' && c<='z') || (c>='A' && c<='Z') || c=='@';
}

class TeX {
    const File& file;
    Output& out;
    Lines lines;
    Words theorems;
    Words hidden;
    std::vector<std::pair<View,Id>> blocks;
    View text;
    size_t i=0;
    Id root;
    std::vector<std::pair<int,Id>> outline;

    Id owner() const {
        if (!blocks.empty()) return blocks.back().second;
        return outline.empty()?root:outline.back().second;
    }

    // TeX discards the newline after a comment, even before an argument.
    void spaces() {
        while (i<text.size()) {
            if (space(text[i])) ++i;
            else if (text[i]=='%') skip_comment();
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

    // A final comment need not end with a newline.
    void skip_comment() { i=std::min(text.size(),text.find('\n',i)); }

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
        if (!literal(name)) return;
        auto pos=lines.location(name);
        Id id=out.node(pos,name,kind);
        out.child(owner(),id,pos,name);
        science::define(out,id,domain,name);
    }

    // A primitive macro's parameter text can contain spaces, punctuation
    // and control tokens such as \{. Only a literal brace starts the body.
    void parameters() {
        while (i<text.size() && text[i]!='{') {
            auto c=text[i++];
            if (c=='%') skip_comment();
            else if (c=='\\') control();
        }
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
        declare(name,"tex-macro","cmd");
        if (cmd=="def" || cmd=="gdef" || cmd=="edef" || cmd=="xdef") parameters();
        else if (cmd.ends_with("DocumentCommand")) group();
        else options();
        group();
    }

    // Form the section tree without requiring intermediate heading levels.
    void heading(int level) {
        options();
        auto title=group();
        if (title.empty() || title.size()>1024) return;
        // Never retain a commented suffix as part of a section title.
        for (size_t n=0;n<title.size();++n) {
            if (title[n]=='\\') ++n;
            else if (title[n]=='%') { title=trim(title.substr(0,n)); break; }
        }
        if (title.empty()) return;
        while (!outline.empty() && outline.back().first>=level) outline.pop_back();
        auto pos=lines.location(title);
        Id id=out.node(pos,title,"tex-section");
        out.child(owner(),id,pos,title);
        outline.emplace_back(level,id);
    }

    // No installed package search. Missing standard classes and packages
    // do not create unresolved calls for projects that omit the TeX distribution.
    void include(View name,View suffix,bool optional,View directory={},bool external=false,View prefix={}) {
        auto path=relative_file(file.path,String(directory)+String(name),suffix);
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
        science::include(out,root,path,external,prefix);
    }

    // Include and reference namespaces are disjoint. Lean blueprint
    // declarations carry the exact public spelling of the target.
    void item(View cmd,View name) {
        if (!literal(name)) return;
        if (cmd=="input" || cmd=="include" || cmd=="subfile" || cmd=="subfileinclude")
            include(name,".tex",false);
        else if (cmd=="usepackage" || cmd=="RequirePackage") include(name,".sty",true);
        else if (cmd=="documentclass" || cmd=="LoadClass") include(name,".cls",true);
        else if (cmd=="bibliography" || cmd=="addbibresource" || cmd=="addglobalbib" ||
                 cmd=="addsectionbib") include(name,".bib",false);
        else if (cmd=="lean") {
            if (name.starts_with("_root_.")) name.remove_prefix(7);
            if (!name.empty()) out.use(owner(),lines.location(name),name,"lean:blueprint:"+String(name));
        } else if (name!="*")
            science::use(out,owner(),lines.location(name),name,citation(cmd)?"bib":"label");
    }

    // Preserve source positions after comma-separated keys and comments.
    // A key split across a comment cannot be represented by one span.
    void items(View cmd,View values) {
        View name;
        bool split=false;
        while (!values.empty()) {
            auto end=values.find_first_of(",%");
            auto part=trim(values.substr(0,end));
            if (!part.empty()) {
                if (!name.empty()) split=true;
                name=part;
            }
            if (end==View::npos) break;
            if (values[end]=='%') {
                auto next=values.find('\n',end);
                if (next==View::npos) break;
                values.remove_prefix(next+1);
                continue;
            }
            if (!split) item(cmd,name);
            name={};
            split=false;
            values.remove_prefix(end+1);
        }
        if (!split) item(cmd,name);
    }

    // Plain TeX also allows an unbraced input filename.
    void list(View cmd) {
        options();
        auto start=i;
        auto values=group();
        if (values.empty() && cmd=="input" && i==start) {
            while (i<text.size() && !space(text[i]) && text[i]!='%' && text[i]!='\\') ++i;
            values=text.substr(start,i-start);
        }
        items(cmd,values);
    }

    // The import package separates the directory and file arguments.
    void import_file() {
        if (i<text.size() && text[i]=='*') ++i;
        auto directory=group();
        auto name=group();
        if (literal(directory) && literal(name) && directory.ends_with('/'))
            include(name,".tex",false,directory);
    }

    // xr and xr-hyper expose labels through an optional literal prefix.
    void external() {
        if (i<text.size() && text[i]=='*') ++i;
        auto prefix=group('[');
        group('[');
        auto name=group();
        if (literal(name) && (prefix.empty() || literal(prefix)))
            include(name,".tex",false,{},true,prefix);
    }

    // Replacement text is inactive, including labels inside it.
    void definition(View cmd) {
        if (i<text.size() && text[i]=='*') ++i;
        auto name=group();
        if (!literal(name)) return;
        if (cmd=="excludecomment") { hidden.insert(name); return; }
        declare(name,"tex-environment","env");
        if (cmd=="newtheorem") {
            theorems.insert(name);
            group('[');
            group();
            group('[');
        } else {
            options();
            auto start=group();
            if (start=="\\comment") hidden.insert(name);
            group();
        }
    }

    // Keep nested environments separate, so closing an inner equation
    // restores its theorem as the owner of subsequent dependencies.
    void environment() {
        auto name=group();
        if (!literal(name)) return;
        if (opaque(name) || hidden.contains(name)) {
            String end="\\end{"+String(name)+"}";
            i=text.find(end,i);
            if (i==View::npos) throw Invalid{};
            i+=end.size();
            return;
        }
        auto pos=lines.location(name);
        auto kind=theorems.contains(name)?View("tex-theorem"):block(name);
        if (!kind.empty()) {
            auto id=out.node(pos,name,kind);
            out.child(owner(),id,pos,name);
            blocks.emplace_back(name,id);
        }
        science::use(out,owner(),pos,name,"env");
    }

    // Standalone chapter fragments need not include a document wrapper.
    void end() {
        auto name=group();
        if (name=="document") i=text.size();
        else if (!blocks.empty() && blocks.back().first==name) blocks.pop_back();
    }

    // Skip inline literal material up to its user-selected delimiter.
    void verb() {
        if (i<text.size() && text[i]=='*') ++i;
        if (i>=text.size()) throw Invalid{};
        if (text[i]=='{') { group(); return; }
        char delimiter=text[i++];
        while (i<text.size() && text[i]!='\n' && text[i]!=delimiter) ++i;
        if (i>=text.size() || text[i]!=delimiter) throw Invalid{};
        ++i;
    }

    // A literal false branch often hides whole examples. Count nested
    // conditionals without evaluating tests or expanding any macros.
    void inactive() {
        // A macro like \ifthenelse is not expanded in a skipped branch
        // and does not require a corresponding \fi.
        static const Words conditionals{
            "if","ifcat","ifnum","ifdim","ifodd","ifvmode","ifhmode","ifmmode","ifinner",
            "ifvoid","ifhbox","ifvbox","ifx","ifeof","iftrue","iffalse","ifcase",
            "ifdefined","ifcsname","iffontchar","ifincsname","ifprimitive","ifpdfprimitive",
            "ifabsnum","ifabsdim","ifpdfabsnum","ifpdfabsdim"
        };
        size_t depth=1;
        while (i<text.size()) {
            char c=text[i++];
            if (c=='%') skip_comment();
            if (c!='\\') continue;
            auto cmd=control();
            if (conditionals.contains(cmd)) ++depth;
            if (cmd=="else" && depth==1) return;
            if (cmd=="fi" && !--depth) return;
        }
    }

    // A command consumes its own syntax only. Bodies of ordinary commands
    // remain visible to the outer scanner, including nested references.
    void command(View cmd) {
        static constexpr View levels[]={"part","chapter","section","subsection","subsubsection","paragraph","subparagraph"};
        for (int level=0;level<7;++level) if (cmd==levels[level]) return heading(level);
        if (cmd=="verb" || cmd=="Verb") verb();
        else if (cmd=="lstinline") { options(); verb(); }
        else if (cmd=="mintinline") { options(); group(); verb(); }
        else if (cmd=="iffalse") inactive();
        else if (cmd=="begin") environment();
        else if (cmd=="end") end();
        else if (cmd=="label") { group('['); declare(group(),"tex-label","label"); }
        else if (cmd=="bibitem") { group('['); declare(group(),"bib-entry","bib"); }
        else if (cmd=="newcommand" || cmd=="renewcommand" || cmd=="providecommand" ||
                 cmd=="NewDocumentCommand" || cmd=="RenewDocumentCommand" ||
                 cmd=="ProvideDocumentCommand" || cmd=="DeclareDocumentCommand" ||
                 cmd=="DeclareRobustCommand" || cmd=="def" || cmd=="gdef" || cmd=="xdef" || cmd=="edef")
            macro(cmd);
        else if (cmd=="newenvironment" || cmd=="renewenvironment" || cmd=="newtheorem" ||
                 cmd=="excludecomment") definition(cmd);
        else if (cmd=="externaldocument") external();
        else if (cmd=="import" || cmd=="subimport" || cmd=="includefrom" ||
                 cmd=="subincludefrom" || cmd=="inputfrom" || cmd=="subinputfrom") import_file();
        else if (cmd=="hyperref") items(cmd,group('['));
        else if (cmd=="crefrange" || cmd=="Crefrange" || cmd=="cpagerefrange" || cmd=="Cpagerefrange") {
            list(cmd);
            items(cmd,group());
        } else if (cmd=="input" || cmd=="include" || cmd=="subfile" || cmd=="subfileinclude" ||
                   cmd=="usepackage" || cmd=="RequirePackage" || cmd=="documentclass" || cmd=="LoadClass" ||
                   cmd=="bibliography" || cmd=="addbibresource" || cmd=="addglobalbib" ||
                   cmd=="addsectionbib" || cmd=="lean" || reference(cmd) || citation(cmd)) list(cmd);
        else if (!cmd.empty() && letter(cmd.front()) && cmd.size()<=1024)
            science::use(out,owner(),lines.location(cmd),cmd,"cmd");
    }

public:
    TeX(const File& f,Output& o):file(f),out(o),lines(f.text),text(f.text),root(page(o,f,"tex-file")) {
        science::start(out,root,f.path);
    }

    // No expansion, file access or execution. References bind after discovery.
    void run() {
        while (i<text.size()) {
            char c=text[i++];
            if (c=='%') skip_comment();
            else if (c=='\\') command(control());
        }
    }
};
}

// Entry point for a single source in the native document dispatcher.
void tex(const File& file,Output& out) { TeX(file,out).run(); }
}
