#pragma once
#include "projects_common.hpp"
#include <optional>

namespace ct::projects {
// Read an XML name, allowing the namespace prefix used by older xbuild files.
inline View xml_name(View& text) {
    size_t i=0;
    while (i<text.size() && (word(text[i]) || text[i]==':' || text[i]=='-' || text[i]=='.')) ++i;
    if (!i || i>256) throw Invalid{};
    auto name=text.substr(0,i);
    text.remove_prefix(i);
    return name;
}

struct XmlElement {
    View name;
    std::string tag;
    View include,project;
    bool active=false;
    bool leaf=true;
    bool defaults=false;
};

// Attribute values remain borrowed. Never expand DTDs, entities or properties.
inline XmlElement xml_element(View& input) {
    XmlElement node;
    node.name=xml_name(input);
    node.tag=lower(node.name.substr(node.name.rfind(':')+1));
    node.active=true;
    while (true) {
        while (!input.empty() && space(input.front())) input.remove_prefix(1);
        if (input.starts_with('>') || input.starts_with("/>")) break;
        auto key=lower(xml_name(input));
        while (!input.empty() && space(input.front())) input.remove_prefix(1);
        if (!input.starts_with('=')) throw Invalid{};
        input.remove_prefix(1);
        while (!input.empty() && space(input.front())) input.remove_prefix(1);
        if (!input.starts_with('"') && !input.starts_with('\'')) throw Invalid{};
        char quote=input.front();
        input.remove_prefix(1);
        auto end=input.find(quote);
        if (end==View::npos) throw Invalid{};
        auto value=input.substr(0,end);
        input.remove_prefix(end+1);
        if ((key=="condition" || key=="exclude") && !trim(value).empty()) node.active=false;
        if (key=="include") node.include=value;
        if (key=="project") node.project=value;
    }
    return node;
}

// Keep direct declarations only. In particular, do not enter tasks, Target,
// Choose, When, inline source code or extensions carrying arbitrary XML.
inline bool known_parent(View parent,View tag) {
    if (parent=="project") return tag=="propertygroup" || tag=="itemgroup" ||
        tag=="importgroup" || tag=="import" || tag=="itemdefinitiongroup";
    if (parent=="importgroup") return tag=="import";
    if (parent=="itemgroup") return tag=="compile" || tag=="clcompile" || tag=="clinclude" ||
        tag=="projectreference";
    if (parent=="itemdefinitiongroup") return tag=="clcompile";
    if (parent=="propertygroup") return tag=="defineconstants" || tag=="includepath" || tag=="assemblyname";
    if (parent=="clcompile") return tag=="preprocessordefinitions" || tag=="additionalincludedirectories";
    return false;
}

// This file's directory is static. ProjectDir is unknown inside imported files.
inline View ms_path(View value,bool project) {
    constexpr View here="$(MSBuildThisFileDirectory)",dir="$(ProjectDir)";
    if (value.starts_with(here)) value.remove_prefix(here.size());
    else if (project && value.starts_with(dir)) value.remove_prefix(dir.size());
    return value;
}

// Separate inherited property placeholders from explicit, unconditional values.
inline void ms_property(Output& out,View tag,View value,bool project) {
    // Property functions can contain separators inside string literals.
    // Never harvest those fragments as macro names or directory paths.
    if (value.find_first_of("'\"[]&")!=View::npos) return;
    if (tag=="defineconstants" || tag=="preprocessordefinitions") {
        parts(value,";,",[&](View item) {
            if (item.find_first_of("$%()")!=View::npos) return;
            if (tag=="defineconstants" && item.find('=')==View::npos)
                parts(item," \t\r\n",[&](View name){out.define(name);});
            else out.define(item);
        });
    } else if (tag=="additionalincludedirectories" || tag=="includepath")
        parts(value,";",[&](View dir){out.include(ms_path(dir,project));});
}

// Scan XML in source order, refusing to retain partial data on malformed tags.
inline void msbuild(Output& out,View text,bool project,View assembly_default) {
    std::vector<XmlElement> stack;
    bool root=false;
    std::optional<std::string> literal_assembly;
    while (!text.empty()) {
        auto end=std::min(text.find('<'),text.size());
        auto body=text.substr(0,end);
        text.remove_prefix(end);
        if (stack.empty() && !trim(body).empty()) throw Invalid{};
        if (text.empty()) break;
        if (text.starts_with("</")) {
            text.remove_prefix(2);
            if (stack.empty() || xml_name(text)!=stack.back().name) throw Invalid{};
            while (!text.empty() && space(text.front())) text.remove_prefix(1);
            if (!text.starts_with('>')) throw Invalid{};
            text.remove_prefix(1);
            auto& node=stack.back();
            if (node.active && node.leaf) ms_property(out,node.tag,body,project);
            if (!assembly_default.empty() && stack.size()>=3 &&
                stack[stack.size()-2].tag=="propertygroup" && node.tag=="assemblyname") {
                auto name=trim(body);
                bool literal=stack.size()==3 && node.active && node.leaf && !name.empty() &&
                    name.size()<=256 &&
                    std::all_of(name.begin(),name.end(),[](char c){return word(c) || c=='.' || c=='-';});
                if (!literal) out.result.assemblyUncertain=true;
                else {
                    auto identity=lower(name);
                    if (literal_assembly && *literal_assembly!=identity)
                        out.result.assemblyUncertain=true;
                    else literal_assembly=std::move(identity);
                }
            }
            stack.pop_back();
            continue;
        }
        if (!stack.empty()) stack.back().leaf=false;
        if (text.starts_with("<!--")) { through(text,"-->"); continue; }
        if (text.starts_with("<?")) { through(text,"?>"); continue; }
        if (text.starts_with("<![CDATA[")) { through(text,"]]>"); continue; }
        text.remove_prefix(1);
        auto node=xml_element(text);
        if (stack.empty()) {
            if (root || node.tag!="project") throw Invalid{};
            root=true;
        } else {
            auto& parent=stack.back();
            node.active=node.active && parent.active && known_parent(parent.tag,node.tag);
            // Per-file ClCompile flags must not leak into other source files.
            node.defaults=parent.tag=="itemdefinitiongroup";
            if (parent.tag=="clcompile" && !parent.defaults) node.active=false;
        }
        if (node.active) {
            auto tag=node.tag;
            if (tag=="import") out.reference(ms_path(trim(node.project),project));
            else if (tag=="projectreference" || tag=="compile" || tag=="clcompile" || tag=="clinclude") {
                if (node.include.find_first_of("'\"[]&")!=View::npos) node.include={};
                parts(node.include,";",[&](View item) {
                    auto value=ms_path(item,project);
                    if (tag=="projectreference") out.reference(value);
                    else out.source(value);
                });
            }
        }
        if (text.starts_with("/>")) {
            // An explicit empty AssemblyName has no stable stem fallback.
            if (!assembly_default.empty() && node.tag=="assemblyname" &&
                !stack.empty() && stack.back().tag=="propertygroup")
                out.result.assemblyUncertain=true;
            text.remove_prefix(2);
        } else {
            if (stack.size()>=max_depth) throw Invalid{};
            text.remove_prefix(1);
            stack.push_back(std::move(node));
        }
    }
    if (!root || !stack.empty()) throw Invalid{};
    // A conditional, generated or conflicting property has no static identity.
    if (!assembly_default.empty() && !out.result.assemblyUncertain)
        out.result.assembly=literal_assembly.value_or(lower(assembly_default));
}
}
