#include "document_scope.hpp"
#include "projects_msbuild.hpp"

namespace ct::documents {
namespace {
using Attribute=std::pair<View,View>;
struct Tag {
    View name;
    std::vector<Attribute> attrs;
    bool closing=false,empty=false;

    View get(View key) const {
        for (auto [k,v]:attrs) if (k==key) return v;
        return {};
    }
};

// The Ant XML subset requires quoted attributes. Never expand entities,
// external DTDs, properties or scripts, even for the project name.
class Xml {
    View input;
    void spaces() {
        while (!input.empty() && space(input.front())) input.remove_prefix(1);
    }
    bool take(View token) {
        if (!input.starts_with(token)) return false;
        input.remove_prefix(token.size());
        return true;
    }
    void skip(View delimiter) {
        auto end=input.find(delimiter);
        if (end==View::npos) throw Invalid{};
        input.remove_prefix(end+delimiter.size());
    }
    View name() {
        try { return projects::xml_name(input); }
        catch (const projects::Invalid&) { throw Invalid{}; }
    }
    // Limit attributes per element to bound duplicate-name checks.
    void attributes(Tag& tag) {
        while (!input.empty()) {
            spaces();
            if (take(">")) return;
            if (tag.closing) throw Invalid{};
            if (take("/>")) { tag.empty=true; return; }
            auto key=name();
            if (tag.attrs.size()>=256) throw Invalid{};
            for (auto [present,_]:tag.attrs) if (key==present) throw Invalid{};
            spaces();
            if (!take("=")) throw Invalid{};
            spaces();
            if (!input.starts_with('"') && !input.starts_with('\'')) throw Invalid{};
            auto quote=input.front();
            input.remove_prefix(1);
            auto end=input.find(quote);
            if (end==View::npos) throw Invalid{};
            tag.attrs.emplace_back(key,input.substr(0,end));
            input.remove_prefix(end+1);
        }
        throw Invalid{};
    }
public:
    explicit Xml(View text):input(text) {}
    // Comments and CDATA may contain complete, inactive target examples.
    bool next(Tag& tag) {
        while (!input.empty()) {
            auto at=input.find('<');
            if (at==View::npos) break;
            input.remove_prefix(at+1);
            if (take("!--")) { skip("-->"); continue; }
            if (take("![CDATA[")) { skip("]]>"); continue; }
            if (take("?")) { skip("?>"); continue; }
            tag.attrs.clear();
            tag.closing=take("/");
            tag.empty=false;
            tag.name=name();
            attributes(tag);
            return true;
        }
        return false;
    }
};

// Ant permits spaces inside a name. Dynamic expansions remain unknown.
bool literal(View value) {
    return !value.empty() && value.size()<=1024 && value.find_first_of("&$@<>")==View::npos;
}

class Ant {
    const File& file;
    Output& out;
    Lines lines;
    Scope names;
    Id project=missing;
    struct Frame { View tag; Id owner; };
    std::vector<Frame> stack;

    // Split the same comma-separated target list as Target.parseDepends.
    void dependencies(Id owner,View value) {
        while (!value.empty()) {
            auto sep=value.find(',');
            auto name=trim(value.substr(0,sep));
            if (literal(name)) names.use(owner,lines.location(name),name,"ant-target");
            if (sep==View::npos) break;
            value.remove_prefix(sep+1);
        }
    }

    // Ant imports expose unqualified targets. Includes require a prefix,
    // so only publish the file dependency for an include.
    void import_file(const Tag& tag) {
        auto name=tag.get("file");
        if (!literal(name)) return;
        auto dest=relative_file(file.path,name);
        if (dest.empty() || document_provider(dest)!="native-ant") return;
        out.use(project,lines.location(name),name,"includes:doc:"+dest);
        if (tag.name=="import") names.add(dest);
    }

    // Process attributes in source order, including depends before name.
    Id open(const Tag& tag) {
        if (stack.empty()) {
            if (project!=missing || tag.name!="project") throw Invalid{};
            auto name=tag.get("name");
            project=out.node({1,1},literal(name)?name:View(file.path),"ant-project");
            out.define(project,"includes:doc:"+file.path);
            auto target=tag.get("default");
            if (literal(target)) names.use(project,lines.location(target),target,"ant-target");
            return project;
        }
        auto owner=stack.back().owner;
        bool top=stack.size()==1;
        if (top && (tag.name=="import" || tag.name=="include")) import_file(tag);
        if (top && (tag.name=="target" || tag.name=="extension-point")) {
            auto name=tag.get("name");
            auto pos=lines.location(tag.name);
            if (!literal(name)) return missing;
            owner=out.node(pos,name,tag.name=="target"?"ant-target":"ant-extension");
            names.define(owner,"ant-target",name);
            out.child(project,owner,pos,name);
            for (auto [k,v]:tag.attrs)
                if (k=="depends" || k=="extensionOf") dependencies(owner,v);
        } else if (owner!=missing && tag.name=="antcall") {
            auto name=tag.get("target");
            if (literal(name)) names.use(owner,lines.location(name),name,"ant-target","calls");
        } else if (owner!=missing && tag.name=="target" && stack.back().tag=="antcall") {
            auto name=tag.get("name");
            if (literal(name)) names.use(owner,lines.location(name),name,"ant-target","calls");
        }
        return owner;
    }
public:
    Ant(const File& f,Output& o):file(f),out(o),lines(f.text),names(o,f.path) {}

    // Discard the entire file on a mismatched closing tag or truncated input.
    void run() {
        Xml xml(file.text);
        Tag tag;
        while (xml.next(tag)) {
            if (tag.closing) {
                if (stack.empty() || stack.back().tag!=tag.name) throw Invalid{};
                stack.pop_back();
                continue;
            }
            if (stack.size()>=128) throw Invalid{};
            auto owner=open(tag);
            if (!tag.empty) stack.push_back({tag.name,owner});
        }
        if (!stack.empty() || project==missing) throw Invalid{};
        names.finish();
    }
};
}
void ant(const File& file,Output& out) { Ant(file,out).run(); }
}
