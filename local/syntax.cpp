#include "context.hpp"
#include "languages/registry.hpp"
#include "syntax.hpp"
#include "boards.hpp"
#include "hdl.hpp"
#include "design.hpp"
#include "facts.hpp"
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <ostream>
#include <unordered_set>

namespace ct::local {
namespace {
// Tree-sitter columns are byte counts since LF, unlike the graph's UTF-16 columns.
TSPoint advance(TSPoint point,Text bytes) {
    for (char c:bytes) {
        if (c=='\n') { ++point.row; point.column=0; }
        else ++point.column;
    }
    return point;
}

bool continuation(Text text,size_t pos) {
    return pos<text.size() && (text[pos]&0xc0)==0x80;
}

// Locate an enclosing named callable, never a class body or free-standing
// initializer. Both delimiters must survive the edit in the same function.
struct Block {
    Text kind;
    Id first=0,last=0;
};
Block enclosing(TSNode root,Id start,Id stop) {
    if (ts_node_has_error(root)) return {};
    auto node=ts_node_descendant_for_byte_range(root,start,stop);
    for (;!ts_node_is_null(node);node=ts_node_parent(node)) {
        Text kind=ts_node_type(node);
        if (kind!="method_definition" && kind!="method_declaration" && kind!="function_declaration" &&
            kind!="function_definition" && kind!="constructor_declaration") continue;
        auto body=ts_node_child_by_field_name(node,"body",4);
        if (ts_node_is_null(body)) return {};
        auto first=ts_node_start_byte(body),last=ts_node_end_byte(body);
        if (first<start && stop<last) return {kind,first,last};
    }
    return {};
}

// Native sites count UTF-16 units. Match even a zero-range syntax rename
// against the physical edit, rather than relying on structural differences.
uint64_t coordinate(Text text,Id byte) {
    auto pos=advance({},text.substr(0,byte));
    Id column=1;
    for (unsigned char c:text.substr(byte-pos.column,pos.column))
        if ((c&192)!=128) column+=1+(c>=240);
    return MethodRange::position(pos.row+1,column);
}

// Validate the enclosing body on both sides of the edit before reusing any facts.
MethodRange safe_edit(const File& before,const File& after,TSTree* old,TSTree* current,
                      const TSInputEdit& edit,extra::TokenEdit& tokens) {
    auto a=enclosing(ts_tree_root_node(old),edit.start_byte,edit.old_end_byte);
    auto b=enclosing(ts_tree_root_node(current),edit.start_byte,edit.new_end_byte);
    if (!a.last || a.kind!=b.kind || a.first!=b.first ||
        a.last-edit.old_end_byte!=b.last-edit.new_end_byte) return {};
    if (after.text[b.first]!='{' || after.text[b.last-1]!='}' ||
        before.text[a.first]!='{' || before.text[a.last-1]!='}') return {};
    // Directives and line splices can alter lexical context outside a body.
    auto changed=[](Text text,Block block) {
        return text.substr(block.first,block.last-block.first).find('#')!=Text::npos;
    };
    if (changed(before.text,a) || changed(after.text,b)) return {};
    // Tree-sitter counts LF only, our native lexer also recognizes a
    // standalone CR. Recompute files where the two coordinate systems differ.
    auto isolatedCR=[](Text text) {
        for (size_t pos=text.find('\r');pos!=Text::npos;pos=text.find('\r',pos+2))
            if (pos+1==text.size() || text[pos+1]!='\n') return true;
        return false;
    };
    if (isolatedCR(before.text) || isolatedCR(after.text)) return {};
    tokens={b.first,a.last,b.last};
    // When a block shrinks, a following method can move into the old
    // block's coordinates. Exclude the union of the old and new spans.
    auto last=std::max(coordinate(before.text,a.last-1),coordinate(after.text,b.last-1));
    return {coordinate(after.text,b.first),last};
}

// Follow the first recovery branch without serializing source text. Offsets
// are byte positions in the BOM-stripped input and may denote a missing token.
void diagnostic(std::ostream& out,TSNode node) {
    if (!ts_node_has_error(node)) { out<<"null"; return; }
    while (!ts_node_is_error(node) && !ts_node_is_missing(node)) {
        TSNode next{};
        for (Id i=0;i<ts_node_child_count(node);++i) {
            auto child=ts_node_child(node,i);
            if (ts_node_has_error(child)) { next=child; break; }
        }
        if (ts_node_is_null(next)) break;
        node=next;
    }
    out<<R"({"startByte":)"<<ts_node_start_byte(node)<<R"(,"endByte":)"<<ts_node_end_byte(node)
       <<R"(,"line":)"<<ts_node_start_point(node).row+1<<R"(,"type":)"<<quote(ts_node_type(node))<<'}';
}

// Represent a batch of changes by one replacement, preserving shared UTF-8 suffixes.
TSInputEdit difference(Text before,Text after) {
    size_t start=0,a=before.size(),b=after.size();
    while (start<a && start<b && before[start]==after[start]) ++start;
    while (start && continuation(before,start)) --start;
    while (a>start && b>start && before[a-1]==after[b-1]) { --a; --b; }
    while (continuation(before,a)) { ++a; ++b; }
    TSPoint from=advance({},before.substr(0,start));
    return {Id(start),Id(a),Id(b),from,advance(from,before.substr(start,a-start)),
            advance(from,after.substr(start,b-start))};
}
}

// A deleted path must not pin a buffer, even if no new source is parsed.
void Parser::forget(Text path) {
    for (auto it=cache.begin();it!=cache.end();++it) {
        if (it->file.path!=path) continue;
        bytes-=it->file.text.size();
        cache.erase(it);
        return;
    }
}

// In addition to the source cache, allow up to four bytes of method rows
// per source byte with a hard limit of 2 MiB for an individual file.
static size_t allowance(const File& file) {
    return std::min<size_t>(2u<<20,std::max<size_t>(8192,file.text.size()*4));
}

// Documents already have native outlines. Large sources and minified
// bundles can cost much more to parse than their extra declarations justify.
// Selection depends only on the input, never on cache warmth or edit order.
static bool prefer_native(const File& file) {
    Text path=file.path;
    return file.text.size()>(1u<<20) || path.ends_with(".min.js") ||
           path.ends_with(".min.cjs") || path.ends_with(".min.mjs") ||
           !document_provider(path).empty();
}

// Edit a copy so that failure cannot leave a cached tree in the wrong coordinate space.
Result Parser::parse(const File& file,uint64_t settings) {
    Result result;
    auto lang=grammar(file);
    // A generated file can expand to a tree much larger than its source.
    // Bound this optional pass independently of retained source bytes.
    if (lang && file.text.size()>treeLimit) {
        forget(file.path);
        ++metrics.oversized;
        lang=nullptr;
    }
    if (automatic) {
        if (lang && prefer_native(file)) {
            forget(file.path);
            lang=nullptr;
        }
        if (lang) ++metrics.autoTree;
        else ++metrics.autoNative;
    }
    if (!lang) { ++metrics.fallback; return result; }
    if (!parser || !ts_parser_set_language(parser.get(),lang))
        throw std::runtime_error("Tree-sitter grammar ABI mismatch");
    Tree old(nullptr,ts_tree_delete);
    for (auto it=cache.begin();it!=cache.end();++it) {
        if (it->file.path!=file.path) continue;
        // A .m or .h file may switch languages between edits.
        if (ts_tree_language(it->tree.get())!=lang) break;
        if (it->file.text==file.text) {
            ++metrics.hits;
            result.tree.reset(ts_tree_copy(it->tree.get()));
            cache.splice(cache.begin(),cache,it);
            return result;
        }
        result.edit=difference(it->file.text,file.text);
        old.reset(ts_tree_copy(it->tree.get()));
        ts_tree_edit(old.get(),&result.edit);
        result.edited=true;
        break;
    }
    using Clock=std::chrono::steady_clock;
    auto start=Clock::now();
    result.tree.reset(ts_parser_parse_string(parser.get(),old.get(),file.text.data(),Id(file.text.size())));
    metrics.parse_ns+=std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now()-start).count();
    if (!result.tree) {
        ts_parser_reset(parser.get());
        throw std::runtime_error("Tree-sitter parse failed");
    }
    if (old) {
        ++metrics.incremental;
        std::free(ts_tree_get_changed_ranges(old.get(),result.tree.get(),&result.ranges));
    } else ++metrics.full;
    Methods methods;
    MethodRange range{};
    extra::TokenEdit tokenEdit{};
    if (old && settings) {
        for (auto& entry:cache) {
            if (entry.file.path!=file.path || entry.settings!=settings) continue;
            range=safe_edit(entry.file,file,entry.tree.get(),result.tree.get(),result.edit,tokenEdit);
            if (range.first) methods=std::move(entry.methods);
            break;
        }
    }
    forget(file.path);
    if (limit && file.text.size()<=limit) {
        while (cache.size()>=8 || bytes+file.text.size()>limit) {
            bytes-=cache.back().file.text.size();
            cache.pop_back();
            ++metrics.evictions;
        }
        cache.push_front({file,Tree(ts_tree_copy(result.tree.get()),ts_tree_delete),settings,std::move(methods)});
        if (settings && old) {
            auto& cached=cache.front().methods;
            cached.begin(range,allowance(file),metrics.methods);
            cached.tokens.begin(tokenEdit,metrics);
        }
        bytes+=file.text.size();
    }
    return result;
}

// Prepare once and hand the same tree to the outline pass after native
// declarations are known. An inspect-only tree has no reusable method facts.
Methods* Parser::prepare(const File& file,uint64_t settings) {
    if (!cacheMethods || !limit) return nullptr;
    prepared=parse(file,settings);
    preparedPath=file.path;
    if (!prepared.tree || cache.empty() || cache.front().file.path!=file.path) return nullptr;
    auto& entry=cache.front();
    if (!prepared.edited && entry.file.text==file.text) {
        entry.settings=settings;
        entry.methods.begin({},allowance(file),metrics.methods);
        entry.methods.tokens.begin({},metrics);
    }
    if (ts_node_has_error(ts_tree_root_node(prepared.tree.get()))) return nullptr;
    return &entry.methods;
}

// Preserve native semantic identities. Syntax-only declarations are searchable
// but never participate in overload resolution or invent new call edges.
void Parser::augment(const File& file,std::vector<Node>& nodes) {
    bool ready=preparedPath==file.path;
    auto result=ready?std::move(prepared):parse(file);
    preparedPath.clear();
    if (ready && !cache.empty() && cache.front().file.path==file.path) cache.front().methods.finish();
    if (!result.tree) return;
    auto root=ts_tree_root_node(result.tree.get());
    if (ts_node_has_error(root)) ++metrics.errors;
    // Documents expose keys and headings only, never literal value leaves.
    if (!document_provider(file.path).empty()) return;
    std::unordered_set<uint64_t> locations;
    auto insert=[&](const Node& n) {
        return locations.insert((uint64_t(n.line)<<32)|n.column).second;
    };
    for (const auto& node:nodes) insert(node);
    for (auto& node:outline(file,root)) {
        if (!insert(node)) continue;
        nodes.push_back(std::move(node));
        ++metrics.added;
    }
}

// Serialize both syntax and inferred results with the same coordinate model.
static void declarations(std::ostream& out,const std::vector<Node>& names) {
    bool first=true;
    for (const auto& n:names) {
        if (!first) out<<',';
        first=false;
        out<<R"({"name":)"<<quote(n.name)<<R"(,"kind":)"<<quote(n.kind)
           <<R"(,"line":)"<<n.line<<R"(,"column":)"<<n.column;
        if (n.provider=="native-inferred") out<<R"(,"signature":)"<<quote(n.signature);
        out<<'}';
    }
    out<<"]}";
}

// Inspect the on-disk text without publishing a graph. A same-shape rename may
// produce no structural changed ranges, so also report the exact textual edit.
void Parser::inspect(const File& file,std::ostream& out,const Languages* languages) {
    auto plugin=registered(languages,file.path);
    if (plugin) {
        Facts facts;
        auto language=plugin->provider;
        if (plugin->primary()) facts=plugin->scan(file);
        else {
            // As in an ordinary preview, use the current buffer without
            // publishing project settings or replacing the session base.
            File temporary=file;
            language=provider(file.path);
            facts=semantic_scan(temporary,{}, {},this,0);
            languages->extend(file,facts,true);
        }
        out<<R"({"path":)"<<quote(file.path)<<R"(,"provider":)"<<quote(language)
           <<R"(,"hasError":)"<<(facts.errors?"true":"false")<<R"(,"declarations":[)";
        declarations(out,facts.nodes);
        return;
    }
    auto result=parse(file);
    if (!result.tree && provider(file.path).empty()) {
        auto facts=scan_inferred(file);
        out<<R"({"path":)"<<quote(file.path)<<R"(,"provider":"native-inferred","hasError":)"
           <<(facts.errors?"true":"false")<<R"(,"declarations":[)";
        declarations(out,facts.nodes);
        return;
    }
    if (!result.tree) {
        auto language=provider(file.path);
        if (!automatic && board_provider(file.path).empty() && hdl_provider(file.path).empty() &&
            design_provider(file.path).empty() && document_provider(file.path).empty() &&
            language!="native-swift" && ir_provider(file.path).empty() && template_provider(file.path).empty())
            throw std::invalid_argument("no Tree-sitter grammar for this file");
        Facts facts;
        if (language=="native-csharp") facts=scan_csharp(file,{});
        else if (language=="native-python") facts=scan_python(file);
        else facts=scan_extra(file);
        out<<R"({"path":)"<<quote(file.path)<<R"(,"provider":)"<<quote(language)
           <<R"(,"hasError":)"<<(facts.errors?"true":"false")<<R"(,"declarations":[)";
        declarations(out,facts.nodes);
        return;
    }
    auto root=ts_tree_root_node(result.tree.get());
    auto names=outline(file,root);
    if (!document_provider(file.path).empty()) names=scan_document(file).nodes;
    else if (objective_c(file) || file.path.ends_with(".metal")) names=scan_apple(file).nodes;
    out<<R"({"path":)"<<quote(file.path)<<R"(,"hasError":)"<<(ts_node_has_error(root)?"true":"false")
       <<R"(,"firstError":)";
    diagnostic(out,root);
    out<<R"(,"changedRanges":)"<<result.ranges<<R"(,"editBytes":)";
    if (!result.edited) out<<"null";
    else out<<'['<<result.edit.start_byte<<','<<result.edit.old_end_byte<<','<<result.edit.new_end_byte<<']';
    out<<R"(,"parseNs":)"<<metrics.parse_ns<<R"(,"declarations":[)";
    declarations(out,names);
}
}
