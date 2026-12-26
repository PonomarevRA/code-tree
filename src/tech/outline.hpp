#pragma once
#include "../scientific_scope.hpp"
#include <deque>

namespace ct::documents::tech {
// All language readers retain byte spans into the original input. Fold only
// lookup keys whose spelling is case-insensitive in that language.
inline char lower(char c) { return c>='A' && c<='Z'?char(c+32):c; }

inline bool starts(View line,View prefix) {
    if (line.size()<prefix.size()) return false;
    for (size_t i=0;i<prefix.size();++i) if (lower(line[i])!=prefix[i]) return false;
    return true;
}

// Capture one quoted path. The receiving reader validates the destination.
inline View literal(View text) {
    text=trim(text);
    if (!text.starts_with('"')) return {};
    auto close=text.find('"',1);
    return close==View::npos?View{}:text.substr(1,close-1);
}

// The page has a synthetic position just beyond its first line. Titles in
// reStructuredText can start at 1:1, including a title followed by CRLF.
class Outline {
    const File& file;
    Output& out;
    Lines locations;
    Scope names;
    View provider;
    Id root;
    std::vector<std::pair<size_t,Id>> stack;
    std::deque<String> normalized;
    Id owner() const { return stack.empty()?root:stack.back().second; }

    // reStructuredText permits whitespace variations in reference names.
    View key(View name) {
        if (provider!="native-rst") return name;
        String folded;
        bool blank=false;
        for (char c:name) {
            if (space(c)) { blank=true; continue; }
            if (blank && !folded.empty()) folded+=' ';
            blank=false;
            folded+=lower(c);
        }
        if (name==folded) return name;
        normalized.push_back(std::move(folded));
        return normalized.back();
    }
public:
    Outline(const File& source,Output& output,View kind):
        file(source),out(output),locations(source.text),names(output,source.path),provider(kind) {
        auto first=View(file.text).substr(0,file.text.find_first_of("\r\n"));
        Pos pos{1,1};
        for (unsigned char c:first) if ((c&192)!=128) pos.column+=1+(c>=240);
        root=out.node(pos,file.path,"document-page");
        out.define(root,"includes:doc:"+file.path);
        out.define(root,"links:page:"+file.path);
        if (provider=="native-typst") science::start(out,root,file.path);
    }

    // Support skipped heading levels without inventing intermediate nodes.
    void heading(size_t level,View title) {
        title=trim(title);
        if (title.empty() || title.size()>1024) return;
        while (!stack.empty() && stack.back().first>=level) stack.pop_back();
        auto pos=locations.location(title);
        auto id=out.node(pos,title,"heading");
        out.child(owner(),id,pos,title);
        stack.emplace_back(level,id);
        if (provider=="native-asciidoc") {
            String slug="_";
            for (char c:title) {
                if (space(c) && slug.back()!='_') slug+='_';
                else if (word(c)) slug+=lower(c);
            }
            if (slug.size()>1) names.define(id,"links:tech",slug);
        } else if (provider!="native-typst") {
            names.define(id,"links:tech",key(title));
            if (provider=="native-org") names.define(id,"links:org-heading",title);
        }
    }

    // Explicit anchor declarations stay separate from their owning section.
    void anchor(View name,bool custom=false) {
        name=trim(name);
        if (name.empty() || name.size()>1024) return;
        auto pos=locations.location(name);
        auto id=out.node(pos,name,"anchor");
        out.child(owner(),id,pos,name);
        if (provider=="native-typst") science::define(out,id,"typst",name);
        else names.define(id,"links:tech",key(name));
        if (custom) names.define(id,"links:org-id",name);
    }

    // The kind restricts a lookup when markup distinguishes IDs and headings.
    void reference(View name,View kind="links:tech") {
        name=trim(name);
        if (name.empty() || name.size()>1024) return;
        if (provider=="native-typst") science::use(out,owner(),locations.location(name),name,kind);
        else names.use(owner(),locations.location(name),key(name),kind,"links");
    }

    // Resolve static destinations in the input namespace. Importing a Typst
    // module alone does not insert its labels into the surrounding text.
    void include(View name,bool visible=true) {
        auto dest=relative_file(file.path,name);
        if (dest.empty() || document_provider(dest)!=provider) return;
        out.use(owner(),locations.location(name),name,"includes:doc:"+dest);
        if (!visible) return;
        if (provider=="native-typst") science::include(out,root,dest);
        else names.add(dest);
    }

    // Bind only submitted local .bib files, never a Typst package or URL.
    void bibliography(View name) {
        auto dest=relative_file(file.path,name);
        if (!dest.ends_with(".bib")) return;
        out.use(owner(),locations.location(name),name,"includes:doc:"+dest);
        science::include(out,root,dest);
    }

    // A qualified target bypasses the local namespace and import search.
    void link(View name,View fragment={},View kind="links:tech",View suffix={}) {
        if (name.empty()) { reference(fragment,kind); return; }
        auto dest=relative_file(file.path,name,suffix);
        if (dest.empty() || document_provider(dest)!=provider || fragment.size()>1024) return;
        auto target=fragment.empty()?"links:page:"+dest:document_key(kind,dest,key(fragment));
        out.use(owner(),locations.location(name),name,target);
    }
    void finish() { names.finish(); }
};
}
