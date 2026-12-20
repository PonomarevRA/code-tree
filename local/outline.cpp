#include "syntax.hpp"
#include <algorithm>
#include <unordered_set>

namespace ct::local {
namespace {
TSNode field(TSNode node,Text name) {
    return ts_node_child_by_field_name(node,name.data(),Id(name.size()));
}

// Only return identifier leaves. Never export source expressions, strings or bodies.
TSNode declaration(TSNode node,Text kind) {
    static const std::unordered_set<Text> named{
        "class_declaration","abstract_class_declaration","class_definition","struct_declaration",
        "interface_declaration","type_alias_declaration","enum_declaration","record_declaration",
        "function_definition","function_declaration","generator_function_declaration","function_signature",
        "method_definition","method_declaration","method_signature","constructor_declaration",
        "property_declaration","local_function_statement","delegate_declaration","namespace_definition",
        "type_definition","enum_specifier","class_specifier","struct_specifier","union_specifier"
    };
    if (kind=="variable_declarator") {
        auto value=field(node,"value");
        if (ts_node_is_null(value)) return {};
        Text type=ts_node_type(value);
        if (type!="arrow_function" && type!="function_expression") return {};
    } else if (!named.contains(kind)) return {};
    if (kind.ends_with("_specifier") && ts_node_is_null(field(node,"body"))) return {};
    auto name=field(node,"name");
    if (!ts_node_is_null(name)) return name;
    // C and C++ wrap the function name in one or more declarators.
    auto part=field(node,"declarator");
    for (int i=0;i<32 && !ts_node_is_null(part);++i) {
        Text type=ts_node_type(part);
        if (type.ends_with("identifier") && type!="qualified_identifier") return part;
        part=field(part,type=="qualified_identifier"?"name":"declarator");
    }
    return {};
}

struct Cursor {
    TSTreeCursor value;
    ~Cursor() { ts_tree_cursor_delete(&value); }
};
struct Item { Id start,end; Text kind; };

// Use a cursor instead of recursing on untrusted nesting. Skip recovery nodes
// and conditional C# regions whose active branch is known only by the binder.
std::vector<Item> collect(TSNode root,bool csharp) {
    std::vector<Item> items;
    Cursor cursor{ts_tree_cursor_new(root)};
    auto c=&cursor.value;
    for (;;) {
        TSNode node=ts_tree_cursor_current_node(c);
        Text kind=ts_node_type(node);
        if (!ts_node_is_error(node) && !(csharp && kind.starts_with("preproc_"))) {
            auto name=declaration(node,kind);
            if (!ts_node_is_null(name) && !ts_node_is_missing(name) && !ts_node_has_error(name)) {
                Text type=ts_node_type(name);
                auto start=ts_node_start_byte(name),end=ts_node_end_byte(name);
                if (type.ends_with("identifier") && type!="qualified_identifier" && end>start && end-start<=1024)
                    items.push_back({start,end,kind});
            }
            if (ts_tree_cursor_goto_first_child(c)) continue;
        }
        while (!ts_tree_cursor_goto_next_sibling(c))
            if (!ts_tree_cursor_goto_parent(c)) return items;
    }
}
}

// Monotone offsets keep UTF-16 conversion linear even on a single minified line.
std::vector<Node> outline(const File& file,TSNode root) {
    auto items=collect(root,file.path.ends_with(".cs"));
    std::sort(items.begin(),items.end(),[](auto a,auto b){return a.start<b.start;});
    std::vector<Node> nodes;
    Id offset=0,line=1,column=1;
    size_t budget=32u<<20;
    for (const auto& item:items) {
        while (offset<item.start) {
            unsigned char c=file.text[offset++];
            if (c=='\n') { ++line; column=1; }
            else if ((c&192)!=128) column+=1+(c>=240);
        }
        auto name=file.text.substr(item.start,item.end-item.start);
        auto cost=sizeof(Node)+file.path.size()+2*name.size()+item.kind.size()+32;
        if (cost>budget) throw std::length_error("syntax outline exceeds 32 MiB budget");
        budget-=cost;
        nodes.push_back({file.path,line,column,name,"syntax:"+std::string(item.kind),name,"tree-sitter"});
    }
    return nodes;
}
}
