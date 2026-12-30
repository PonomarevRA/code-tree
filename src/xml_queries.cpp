#include "native_diagnostic.hpp"
#include "xml_query/expressions.hpp"
#include "xml_query/embedded.hpp"
#include "xml_query/prolog.hpp"

namespace ct::documents::xmlq {
namespace {
// XQuery modules expose only explicitly named top-level declarations.
class Query : public Expressions {
    bool isolated;
    // The prolog is delimited by outer semicolons. Bodies can contain
    // nested function calls and expressions in direct XML constructors.
    static size_t boundary(const Tokens& t,size_t i) {
        while (i<t.size() && t.at(i)!=";") i=t[i].next;
        return i;
    }
    // A location hint is accepted only for a direct module import.
    void header(const Tokens& t,size_t begin,size_t end) {
        size_t i=begin;
        while (i<end && t.at(i)!="namespace") i=t[i].next;
        if (i+3>=end || !t[i+1].name() || t.at(i+2)!="=" || !t[i+3].literal) return;
        auto uri=t.at(i+3);
        if (namespaces.size()>=512) throw Invalid{};
        namespaces.emplace_back(t.at(i+1),uri.substr(1,uri.size()-2));
        if (isolated || t.at(begin)!="import" || t.at(begin+1)!="module" || t.at(i+4)!="at") return;
        for (size_t k=i+5;k<end;++k) {
            auto token=t.at(k);
            if (t[k].literal) include(token.substr(1,token.size()-2),"native-xquery");
        }
    }
    // Keep parameters local to this declaration, including recursive calls.
    void function(const Tokens& t,size_t i,size_t end) {
        if (i+1>=end || !t[i].name() || t.at(i+1)!="(") throw Invalid{};
        auto id=node(root,t.at(i),"xquery-function");
        define(id,t.at(i),"function",t.arity(i+1));
        auto depth=level();
        auto j=t[i+1].next;
        for (size_t k=i+2;k+1<j;k=t[k].next) {
            if (t.at(k)=="$" && t[k+1].name()) {
                auto name=t.at(k+1);
                local(name,node(id,name,"xquery-param"));
            }
        }
        while (j<end && t.at(j)!="{") j=t[j].next;
        if (j<end) expression(t,j+1,t[j].next-1,id);
        restore(depth);
    }
    // Skip annotation arguments before inspecting the declaration kind.
    void declaration(const Tokens& t,size_t i,size_t end) {
        if (t.at(i)!="declare") { header(t,i,end); return; }
        size_t k=i+1;
        while (k<end && t.at(k)=="%") {
            k+=2;
            if (k<end && t.at(k)=="(") k=t[k].next;
        }
        if (t.at(k)=="function") function(t,k+1,end);
        else if (t.at(k)=="variable") {
            if (k+2>=end || t.at(k+1)!="$" || !t[k+2].name()) throw Invalid{};
            auto name=t.at(k+2);
            auto id=node(root,name,"xquery-variable");
            define(id,name,"var");
            expression(t,k+3,end,id);
        } else if (t.at(k)=="namespace") header(t,i,end);
    }
public:
    Query(const File& f,Output& o,bool xpath,bool embedded=false):
        Expressions(f,o,xpath?"xpath-expression":"xquery-module"),isolated(embedded) {}
    // XPath has an expression body only. XQuery also admits a prolog.
    void run(bool xpath) {
        Tokens t(file.text);
        size_t i=0;
        while (!xpath && (t.at(i)=="xquery" || t.at(i)=="import" ||
                          t.at(i)=="module" || t.at(i)=="declare")) {
            auto end=boundary(t,i);
            if (end==t.size()) throw Invalid{};
            declaration(t,i,end);
            i=end+1;
        }
        expression(t,i,t.size(),root);
        scope.finish();
    }
};

// Carry instruction ownership and lexical state through literal result
// elements. No match-pattern execution or apply-templates dispatch is assumed.
class Stylesheet : public Expressions {
    struct Frame {
        View tag,instruction,name;
        Id owner;
        size_t bindings,namespaces;
        size_t arity=0;
    };
    std::vector<Frame> stack;

    // XML prefixes may change at any element. Respect an explicit rebinding
    // of the conventional xsl prefix to an unrelated namespace.
    View instruction(const Tag& tag) {
        constexpr View xslt="http://www.w3.org/1999/XSL/Transform";
        for (auto [name,value]:tag.attributes) {
            if (name!="xmlns" && !name.starts_with("xmlns:")) continue;
            if (namespaces.size()>=512) throw Invalid{};
            namespaces.emplace_back(name.substr(std::min<size_t>(6,name.size())),value);
        }
        auto colon=tag.name.find(':');
        auto prefix=colon==View::npos?View{}:tag.name.substr(0,colon);
        auto uri=resolve(prefix);
        if (uri==xslt || (uri.empty() && prefix=="xsl")) return tag.name.substr(colon+1);
        return {};
    }
    // A local variable becomes visible to following siblings, never to
    // its own initializer. Global variables use the file import resolver.
    void close(View tag) {
        if (stack.empty() || stack.back().tag!=tag) throw Invalid{};
        auto frame=stack.back();
        stack.pop_back();
        restore(frame.bindings);
        if (!frame.name.empty()) {
            auto kind=frame.instruction;
            if (kind=="function") define(frame.owner,frame.name,"function",frame.arity);
            if (kind=="variable" || kind=="param") {
                if (stack.size()==1) define(frame.owner,frame.name,"var");
                else local(frame.name,frame.owner);
                if (kind=="param" && !stack.empty() && stack.back().instruction=="function")
                    ++stack.back().arity;
            }
        }
        namespaces.resize(frame.namespaces);
    }
    // Any attribute on a literal result element can contain a template.
    // XSLT instructions expose expressions only at selected attributes.
    void attributes(const Tag& tag,const Frame& frame) {
        for (auto [name,value]:tag.attributes) {
            if (value.empty() || name=="xmlns" || name.starts_with("xmlns:")) continue;
            bool avt=frame.instruction.empty();
            if (avt && value.find('{')==View::npos) continue;
            if (!avt && name!="select" && name!="test" && name!="match" && name!="use" &&
                name!="group-by" && name!="group-adjacent") continue;
            Tokens t(value,avt);
            expression(t,0,t.size(),frame.owner);
        }
    }
    // Attribute order must not affect the owner of an expression.
    void open(const Tag& tag) {
        if (stack.size()>=256) throw Invalid{};
        size_t saved=namespaces.size();
        auto kind=instruction(tag);
        auto name=tag.get("name");
        Id parent=stack.empty()?root:stack.back().owner;
        Id owner=parent;
        if (kind=="include" || kind=="import") include(tag.get("href"),"native-xslt");
        else if (kind=="template") {
            if (!name.empty()) {
                owner=node(parent,name,"xslt-template");
                define(owner,name,"template");
            } else if (auto match=tag.get("match");!match.empty())
                owner=node(parent,match,"xslt-match");
        } else if (!name.empty()) {
            if (kind=="call-template") use(owner,name,"template","calls");
            else if (kind=="variable") owner=node(parent,name,"xslt-variable");
            else if (kind=="param") owner=node(parent,name,"xslt-param");
            else if (kind=="function") owner=node(parent,name,"xslt-function");
        }
        stack.push_back({tag.name,kind,name,owner,level(),saved});
        attributes(tag,stack.back());
        if (tag.empty) close(tag.name);
    }
public:
    Stylesheet(const File& f,Output& o):Expressions(f,o,"xslt-stylesheet") {}
    // Ignore text content and comments without parsing external resources.
    void run() {
        View s=file.text;
        size_t i=0;
        bool seen=false;
        View expected;
        while ((i=s.find('<',i))!=View::npos) {
            if (s.substr(i).starts_with("<!DOCTYPE")) {
                size_t start=i;
                try {
                    if (seen || !expected.empty()) throw Invalid{};
                    expected=doctype(s,i);
                } catch (const Invalid&) {
                    auto point=Lines(s).location(s.substr(start));
                    throw SourceFailure("XML_DOCTYPE",point.line,point.column);
                }
                continue;
            }
            auto end=markup(s,i);
            if (end!=i) { i=end; continue; }
            Tag tag(s,i);
            if (tag.close) close(tag.name);
            else {
                if (!seen && !expected.empty() && expected!=tag.name) throw Invalid{};
                if (stack.empty() && seen) throw Invalid{};
                seen=true;
                open(tag);
            }
        }
        if (!seen || !stack.empty()) throw Invalid{};
        scope.finish();
    }
};
}
}

namespace ct::documents {
// Native document scanner shared by stream, directory and archive ingestion.
void xml_queries(const File& file,Output& out,View provider) {
    if (provider=="native-xslt") xmlq::Stylesheet(file,out).run();
    else xmlq::Query(file,out,provider=="native-xpath").run(provider=="native-xpath");
}

// Use the ordinary document binder without exposing any host declarations.
// Local variable edges already emitted by Expressions keep their ordinals.
static Facts isolated_edges(const File& file,Facts parsed) {
    if (parsed.nodes.size()>1024 || parsed.hardware.size()>262144) throw Invalid{};
    auto binder=extra_resolver();
    binder->add(file.path,0,parsed);
    Graph graph;
    graph.nodes=std::move(parsed.nodes);
    binder->bind(file.path,0,parsed,graph);
    if (graph.edges.size()>2048) throw Invalid{};
    Writer links;
    links.data=std::move(parsed.hardware);
    for (const auto& edge:graph.edges) {
        links.number(edge.source);
        links.number(edge.target);
        links.number(edge.site.line);
        links.number(edge.site.column);
        links.text(edge.site.name);
        links.text(edge.site.reason);
    }
    if (links.data.size()>262144) throw Invalid{};
    Facts result;
    for (auto& n:graph.nodes) n.unresolved.clear();
    result.nodes=std::move(graph.nodes);
    result.hardware=std::move(links.data);
    return result;
}

// Imported namespace prefixes remain available for qualified names, while
// file dependencies and unresolved names never cross a literal boundary.
Facts embedded_xml(const File& expression,bool xquery) {
    try {
        if (expression.text.size()>16384 || expression.path.size()>4096 ||
            trim(expression.text).empty()) throw Invalid{};
        Output out(expression,xquery?"native-xquery":"native-xpath");
        xmlq::Query(expression,out,!xquery,true).run(!xquery);
        return isolated_edges(expression,out.finish());
    } catch (const Invalid&) {
        Facts failed;
        failed.errors=1;
        return failed;
    }
}
}
