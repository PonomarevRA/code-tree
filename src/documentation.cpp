#include "documentation.hpp"
#include "doc_comments.hpp"
#include "python_lexer.hpp"
#include <map>
#include <tuple>

namespace ct {
namespace {
Text trim(Text s) {
    auto first=s.find_first_not_of(" \t\r\n");
    return first==Text::npos ? Text{} : s.substr(first,s.find_last_not_of(" \t\r\n")-first+1);
}

// Consume a physical line while retaining the source's one-based line numbers.
Text line(Text& rest) {
    auto split=rest.find_first_of("\r\n");
    Text result=rest.substr(0,split);
    rest.remove_prefix(result.size());
    if (!rest.empty()) rest.remove_prefix(rest.starts_with("\r\n")?2:1);
    return trim(result);
}

bool consume(Text& text,Text prefix) {
    if (!text.starts_with(prefix)) return false;
    text=trim(text.substr(prefix.size()));
    return true;
}

// Only a standalone contiguous comment immediately above a declaration is
// eligible. A closing delimiter followed by code breaks adjacency.
class Comment {
    Text closing;
    bool overflow=false;
    std::string content;

    // Split one-line JSDoc into fields without scanning the rest of the
    // comment repeatedly. An unrelated large comment may be discarded.
    void append(Text body) {
        if (body.empty() || overflow) return;
        if (content.size()+body.size()>(64u<<10)) { overflow=true; return; }
        for (size_t i=0;i<body.size();++i) {
            char c=body[i];
            if (c==' ' || c=='\t') {
                auto tail=body.substr(i+1);
                if (tail.starts_with("@param ") || tail.starts_with("@return ") ||
                    tail.starts_with("@returns ")) c='\n';
            }
            content+=c;
        }
        content+='\n';
    }
public:
    // Opening and closing markers must belong to the same comment syntax.
    void scan(Text text,const doc::Style& style,bool firstColumn) {
        if (closing.empty()) {
            if (!content.empty() && doc::decoration(text,style)) return;
            if (text.starts_with("/*")) closing="*/";
            else if (style.xml && text.starts_with("<!--")) closing="-->";
            else if (style.marker=="{#" && text.starts_with("{#")) closing="#}";
            if (!closing.empty()) {
                content.clear();
                overflow=false;
                text.remove_prefix(closing=="-->"?4:2);
            }
        }
        if (!closing.empty()) {
            auto end=text.find(closing);
            bool star=closing=="*/";
            if (end!=Text::npos) {
                auto tail=trim(text.substr(end+closing.size()));
                closing={};
                if (!tail.empty()) { content.clear(); overflow=false; return; }
                text=text.substr(0,end);
            }
            text=trim(text);
            if (star) consume(text,"*");
        } else if (style.abap && ((firstColumn && text.starts_with('*')) || text.starts_with('"'))) {
            text.remove_prefix(1);
        } else if (!style.marker.empty() && text.starts_with(style.marker)) {
            text.remove_prefix(style.marker.size());
            if (style.marker=="#" && text.starts_with('\'')) text.remove_prefix(1);
            else while (text.starts_with(style.marker.back())) text.remove_prefix(1);
        } else if (text.starts_with("//")) {
            text.remove_prefix(2);
            if (text.starts_with('/') || text.starts_with('!')) text.remove_prefix(1);
        } else if (text.starts_with("# ") || text=="#") {
            text.remove_prefix(1);
        } else {
            content.clear();
            overflow=false;
            return;
        }
        append(trim(text));
    }
    Text body() const {
        if (!closing.empty()) return {};
        if (overflow) throw std::length_error("documentation block exceeds 64 KiB");
        return trim(content);
    }
};

// A docstring must be a single static literal. The native lexer returns
// r/u prefixes separately, so verify adjacency in the original buffer.
Text python_literal(py::Tokens body) {
    if (body.size()==2 && (body[0].text=="r" || body[0].text=="R" ||
                           body[0].text=="u" || body[0].text=="U") &&
        body[0].text.data()+1==body[1].text.data()) body=body.subspan(1);
    if (body.size()!=1) return {};
    auto literal=body[0].text;
    if (literal.size()<2 || (literal.front()!='"' && literal.front()!='\'')) return {};
    auto width=literal.starts_with("\"\"\"") || literal.starts_with("'''") ? 3u : 1u;
    if (literal.size()<2*width || literal.back()!=literal.front()) return {};
    // The lexer has verified the closing delimiter and skipped escapes.
    // Keep the spelling as written, including any backslashes.
    return trim(literal.substr(width,literal.size()-2*width));
}

using Docstrings=std::map<uint64_t,Text>;
uint64_t location(Id line,Id column) { return (uint64_t(line)<<32)|column; }

// One bounded lexical pass handles multiline signatures, indentation and
// comment-only lines. A pending header expires on its first real statement.
Docstrings python_docs(Text text) {
    Docstrings result;
    try {
        py::Lexer lexer(text);
        std::vector<py::Token> tokens;
        Id indent=0,headerIndent=0;
        uint64_t pending=0;
        while (lexer.next(tokens,indent)) {
            py::Tokens body=tokens;
            if (pending && indent>headerIndent) {
                auto doc=python_literal(body);
                if (!doc.empty()) result.emplace(pending,doc);
            }
            pending=0;
            if (body.front().text=="async") body=body.subspan(1);
            if (body.size()<3 || (body[0].text!="def" && body[0].text!="class") || !body[1].word) continue;
            auto key=location(body[1].line,body[1].column);
            for (size_t i=2;i<body.size();++i) {
                if (body[i].depth || body[i].text!=":") continue;
                if (i+1==body.size()) {
                    pending=key;
                    headerIndent=indent;
                } else {
                    auto doc=python_literal(body.subspan(i+1));
                    if (!doc.empty()) result.emplace(key,doc);
                }
                break;
            }
        }
    } catch (const py::InvalidSource&) {
        return {};
    }
    return result;
}

// Keep comment text as plain data. Neither markup nor external entities are
// evaluated. Recognize only the common .NET documentation elements.
struct Description {
    std::string summary,returns;
    std::map<std::string,std::string> params;

    static void add(std::string& field,Text part) {
        if (part.empty()) return;
        if (!field.empty()) field+=' ';
        field+=part;
    }

    void xml(Text text) {
        while (!text.empty()) {
            auto open=text.find('>');
            if (open==Text::npos || !text.starts_with('<')) break;
            auto tag=trim(text.substr(1,open-1));
            text.remove_prefix(open+1);
            auto name=tag.substr(0,tag.find_first_of(" \t"));
            if (name.empty() || name.size()>32) break;
            std::string close="</"+std::string(name)+">";
            auto end=text.find(close);
            if (end==Text::npos) break;
            auto body=trim(text.substr(0,end));
            text=trim(text.substr(end+close.size()));
            if (name=="summary") add(summary,body);
            else if (name=="returns") add(returns,body);
            else if (name=="param") {
                auto attr=trim(tag.substr(name.size()));
                if (!consume(attr,"name") || !consume(attr,"=") || attr.size()<3 ||
                    (attr.front()!='"' && attr.front()!='\'') || attr.back()!=attr.front()) continue;
                attr=attr.substr(1,attr.size()-2);
                if (attr.find_first_of(" \t\"'")==Text::npos) add(params[std::string(attr)],body);
            }
        }
    }

    // Parse JSDoc types and optional names, Doxygen directions and simple
    // Swift/Sphinx parameter labels. Never copy default values as names.
    std::string* parameter(Text text) {
        if (text.starts_with('{')) {
            auto end=text.find('}');
            if (end==Text::npos) return nullptr;
            text=trim(text.substr(end+1));
        }
        if (!consume(text,"[in]") && !consume(text,"[out]")) consume(text,"[in,out]");
        auto name=text.substr(0,text.find_first_of(" \t:"));
        text=trim(text.substr(name.size()));
        if (name.starts_with('[') && name.ends_with(']')) name=name.substr(1,name.size()-2);
        name=name.substr(0,name.find('='));
        if (name.empty() || name.size()>1024) return nullptr;
        if (!consume(text,":")) consume(text,"- ");
        auto& field=params[std::string(name)];
        add(field,text);
        return &field;
    }

    // Identify Google-style "name (type): description" rows. A wrapped
    // description remains associated with the previous parameter.
    static Text argument_name(Text item) {
        item=trim(item);
        if (auto type=item.find(" (");type!=Text::npos && item.ends_with(')')) item=item.substr(0,type);
        while (item.starts_with('*')) item.remove_prefix(1);
        if (item.empty() || item.size()>1024 || !py::initial(item.front())) return {};
        for (auto c:item) if (!py::part(c)) return {};
        return item;
    }

    // Google sections and Sphinx fields are independent of Python execution.
    // Other sections cannot become part of the last parameter description.
    void python(Text text) {
        if (text.size()>(64u<<10)) throw std::length_error("docstring exceeds 64 KiB");
        bool arguments=false;
        std::string* current=&summary;
        while (!text.empty()) {
            Text part=line(text);
            if (part=="Args:" || part=="Arguments:" || part=="Parameters:" || part=="Keyword Args:") {
                arguments=true;
                current=nullptr;
            } else if (consume(part,"Returns:") || consume(part,":return:") || consume(part,":returns:")) {
                arguments=false;
                current=&returns;
                add(returns,part);
            } else if (part=="Raises:" || part=="Examples:" || part=="Notes:" || part=="Yields:") {
                arguments=false;
                current=nullptr;
            } else if (consume(part,":param ")) {
                arguments=false;
                current=nullptr;
                auto colon=part.find(':');
                if (colon==Text::npos) continue;
                auto key=trim(part.substr(0,colon));
                auto space=key.find_last_of(" \t");
                if (space!=Text::npos) key=key.substr(space+1);
                key=argument_name(key);
                if (key.empty()) continue;
                current=&params[std::string(key)];
                add(*current,trim(part.substr(colon+1)));
            } else if (part.starts_with(':')) current=nullptr;
            else {
                if (auto colon=part.find(':');arguments && colon!=Text::npos) {
                    auto name=argument_name(part.substr(0,colon));
                    if (!name.empty()) {
                        current=&params[std::string(name)];
                        part=trim(part.substr(colon+1));
                    }
                }
                if (current) add(*current,part);
            }
        }
    }

    // Unrecognized tags stop the current field. Plain lines continue the
    // preceding summary, parameter, or return description.
    void parse(Text text) {
        if (text.starts_with("<summary>") || text.starts_with("<param ") || text.starts_with("<returns>")) {
            xml(text);
            return;
        }
        std::string* current=&summary;
        while (!text.empty()) {
            Text part=line(text);
            if (consume(part,"@brief ") || consume(part,"\\brief ")) {
                current=&summary;
                add(*current,part);
            } else if (part.starts_with("@param[") || part.starts_with("\\param[")) {
                current=parameter(part.substr(6));
            } else if (consume(part,"@param ") || consume(part,"\\param ") || consume(part,":param ") ||
                consume(part,"- Parameter ")) current=parameter(part);
            else if (consume(part,"@return ") || consume(part,"@returns ") || consume(part,"\\return ") ||
                     consume(part,"\\returns ") ||
                     consume(part,":returns:") || consume(part,":return:") || consume(part,"- Returns:")) {
                if (part.starts_with('{') && part.find('}')!=Text::npos) part=trim(part.substr(part.find('}')+1));
                current=&returns;
                add(*current,part);
            } else if (part.starts_with('@')) current=nullptr;
            else if (current) add(*current,part);
        }
    }

    void emit(std::string& out,const Node& node) const {
        if (summary.empty() && params.empty() && returns.empty()) return;
        out+=R"({"file":)"+quote(node.file)+R"(,"line":)"+std::to_string(node.line)+
            R"(,"column":)"+std::to_string(node.column)+R"(,"name":)"+quote(node.name)+
            R"(,"summary":)"+quote(summary)+R"(,"params":{)";
        bool first=true;
        for (const auto& [name,body]:params) {
            if (!first) out+=',';
            first=false;
            out+=quote(name)+":"+quote(body);
        }
        out+='}';
        if (!returns.empty()) out+=R"(,"returns":)"+quote(returns);
        out+="}\n";
        if (out.size()>(32u<<20)) throw std::length_error("file documentation exceeds 32 MiB");
    }
};
}

// Providers append declarations in different passes. Sort just the pointers
// and stream the lines once. Each block belongs to at most one declaration.
std::string documentation(const File& file,const std::vector<Node>& nodes) {
    std::vector<const Node*> sorted;
    for (const auto& node:nodes) {
        if (node.provider=="native-structure" || node.kind.starts_with("embedded:")) continue;
        // Page anchors can occupy a synthetic column on the first line.
        // Consuming that line would hide a leading comment on the first rule.
        if (node.kind=="module" || node.kind=="project" || node.kind=="file" ||
            (node.line==1 && node.name==file.path)) continue;
        sorted.push_back(&node);
    }
    std::sort(sorted.begin(),sorted.end(),[](auto a,auto b) {
        return std::tie(a->line,a->column)<std::tie(b->line,b->column);
    });
    if (sorted.empty()) return {};
    Text provider=sorted.front()->provider;
    if (provider.starts_with("native-")) provider.remove_prefix(7);
    const auto style=doc::style(provider);
    Docstrings strings;
    if (file.path.ends_with(".py")) strings=python_docs(file.text);
    Text rest=file.text;
    Id row=1;
    std::string out;
    Comment comment;
    for (auto node:sorted) {
        if (node->line<row) continue;
        while (!rest.empty() && row<node->line) {
            bool firstColumn=rest.front()!=' ' && rest.front()!='\t';
            comment.scan(line(rest),style,firstColumn);
            ++row;
        }
        if (rest.empty()) break;
        Description data;
        auto found=strings.find(location(node->line,node->column));
        if (found!=strings.end()) data.python(found->second);
        else if (auto body=comment.body(); !body.empty()) data.parse(body);
        data.emit(out,*node);
        comment={};
        line(rest);
        ++row;
    }
    return out;
}
}
