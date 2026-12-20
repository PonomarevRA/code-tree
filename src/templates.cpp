#include "documents.hpp"
#include <set>

namespace ct {
std::string template_provider(std::string_view path) {
    if (path.ends_with(".liquid")) return "native-liquid";
    if (path.ends_with(".j2") || path.ends_with(".jinja2") || path.ends_with(".jinja")) return "native-jinja";
    if (path.ends_with(".twig")) return "native-twig";
    if (path.ends_with(".hbs") || path.ends_with(".handlebars")) return "native-handlebars";
    if (path.ends_with(".mustache")) return "native-mustache";
    return {};
}
}

namespace ct::templates {
using namespace documents;

// Use a logical loader root without accessing the filesystem. A component
// named snippets or partials is visible by its short name inside this root.
static String root(View path) {
    size_t end=0;
    while (end<path.size()) {
        auto slash=path.find('/',end);
        if (slash==View::npos) break;
        auto part=path.substr(end,slash-end);
        if (part=="templates" || part=="views" || part=="snippets" || part=="sections" ||
            part=="layout" || part=="partials" || part=="_includes") return String(path.substr(0,end));
        end=slash+1;
    }
    return {};
}

// Return a literal token only. A dynamic expression never becomes a guessed path.
static View name(View s,bool bare) {
    s=trim(s);
    if (s.empty()) return {};
    bool quoted=s.front()=='"' || s.front()==39;
    if (!quoted && !bare) return {};
    auto quote=s.front();
    if (quoted) s.remove_prefix(1);
    size_t n=0;
    while (n<s.size() && (word(s[n]) || s[n]=='/' || s[n]=='.')) ++n;
    if (!n || n>1024 || (quoted && (n==s.size() || s[n]!=quote))) return {};
    auto tail=s.substr(n+size_t(quoted));
    if (!tail.empty() && !space(tail.front()) && tail.front()!=',' && tail.front()!='(') return {};
    if (trim(tail).starts_with("~") || trim(tail).starts_with("+") || trim(tail).starts_with("|")) return {};
    auto value=s.substr(0,n);
    if (value.front()=='/' || value.find("..")!=View::npos) return {};
    return value;
}

class Scanner {
    const File& file;
    String language,base,prefix;
    bool liquid,partial;
    Output out;
    Lines lines;
    Id page;
    struct Block { View kind; Id id; };
    std::vector<Block> blocks;
    std::unordered_map<View,String> modules;
    std::set<View> variables;
    View opaque;
    size_t commentDepth=0;
    Id owner() const { return blocks.empty()?page:blocks.back().id; }

    // Register exact and extension-free loader names once each. The common
    // binder rejects collisions, even if a competing partial arrives later.
    void publish() {
        View path=View(file.path).substr(base.size());
        std::set<String> names;
        auto add=[&](View p) {
            names.emplace(p);
            names.emplace(p.substr(0,p.rfind('.')));
        };
        add(path);
        auto part=path.substr(0,path.find('/'));
        if (part=="templates" || part=="views" || part=="partials" || part=="snippets" || part=="_includes") {
            auto shortPath=path.substr(part.size()+1);
            add(shortPath);
            if (partial && shortPath.starts_with("partials/")) add(shortPath.substr(9));
        }
        for (auto& key:names) {
            out.define(page,"includes:"+prefix+key);
            if (!partial && !liquid) out.define(page,"inherits:"+prefix+key);
        }
    }

    // Include references are static facts only. Do not open a referenced
    // path or execute a filter, helper, expression or template engine.
    void include(View tag,View args) {
        auto target=name(args,partial);
        if (target.empty()) return;
        String key(target);
        if (target.starts_with("./")) {
            View path=View(file.path).substr(base.size());
            key=String(path.substr(0,path.rfind('/')+1))+String(target.substr(2));
        } else if (liquid && tag=="section") key="sections/"+key;
        else if (liquid && tag=="layout") key="layout/"+key;
        String relation=tag=="extends"?"inherits:":"includes:";
        out.use(owner(),lines.location(target),target,relation+prefix+key);
        if (tag=="import") {
            auto tail=trim(args.substr(size_t(target.data()-args.data())+target.size()+1));
            if (!tail.starts_with("as ")) return;
            auto alias=name(tail.substr(3),true);
            if (!alias.empty() && !modules.emplace(alias,key).second) modules.at(alias).clear();
        }
    }

    // Restrict macro calls to a leading expression and an explicit import
    // or a definition in the current file. Filters and attribute reads differ.
    void expression(View body) {
        if (partial) return;
        if (liquid) {
            auto first=body.substr(0,body.find_first_of(" .|[\t\r\n"));
            if (!first.empty() && first.size()<=1024 && word(first.front()) && variables.contains(first))
                out.use(owner(),lines.location(first),first,"uses:liquid:"+file.path+":"+String(first));
            return;
        }
        auto call=name(body,true);
        if (call.empty() || !trim(body.substr(call.size())).starts_with("(")) return;
        auto dot=call.find('.');
        String source=String(View(file.path).substr(base.size()));
        if (dot!=View::npos) {
            auto it=modules.find(call.substr(0,dot));
            if (it==modules.end() || it->second.empty()) return;
            source=it->second;
            call.remove_prefix(dot+1);
        }
        if (!call.empty()) out.use(owner(),lines.location(call),call,prefix+source+"#"+String(call));
    }

    // Keep the nesting owner of a literal include or macro call. Ignore
    // unrelated control tags so the surrounding block remains the caller.
    void statement(View body) {
        auto tag=body.substr(0,body.find_first_of(" \t\r\n"));
        auto args=trim(body.substr(tag.size()));
        if (!opaque.empty()) {
            if (tag==opaque) opaque={};
            return;
        }
        // Liquid comments can nest. A raw block inside them also hides
        // endcomment tags until endraw. No child statement emits facts.
        if (liquid && (commentDepth || tag=="comment")) {
            if (tag=="comment") ++commentDepth;
            else if (tag=="endcomment") --commentDepth;
            else if (tag=="raw") opaque="endraw";
            return;
        }
        if (liquid && tag=="liquid") {
            // Inside a liquid block, each physical line is a statement.
            while (!args.empty()) {
                auto cut=args.find('\n');
                auto line=trim(args.substr(0,cut));
                if (!line.starts_with("liquid")) statement(line);
                if (cut==View::npos) break;
                args.remove_prefix(cut+1);
            }
        } else if (liquid && (tag=="assign" || tag=="capture")) {
            auto label=args.substr(0,args.find_first_of("= \t\r\n"));
            if (label.empty() || label.size()>1024 || !word(label.front())) return;
            auto pos=lines.location(label);
            auto id=out.node(pos,label,tag);
            out.child(owner(),id,pos,label);
            out.define(id,"uses:liquid:"+file.path+":"+String(label));
            variables.insert(label);
            if (tag=="capture") {
                if (blocks.size()>=128) throw Invalid{};
                blocks.push_back({tag,id});
            }
        } else if (liquid && tag=="schema") opaque="endschema";
        else if (liquid && tag=="doc") opaque="enddoc";
        else if (tag=="raw") opaque="endraw";
        else if (tag=="comment") opaque="endcomment";
        else if (tag=="verbatim") opaque="endverbatim";
        else if (tag=="include" || (liquid && (tag=="render" || tag=="section" || tag=="layout")) ||
                 (!liquid && (tag=="extends" || tag=="import" || tag=="from" || tag=="embed")))
            include(tag,args);
        else if (!liquid && (tag=="block" || tag=="macro")) {
            auto label=name(args,true);
            if (label.empty()) return;
            if (blocks.size()>=128) throw Invalid{};
            auto pos=lines.location(label);
            auto id=out.node(pos,label,tag);
            out.child(owner(),id,pos,label);
            if (tag=="macro") {
                auto path=View(file.path).substr(base.size());
                out.define(id,prefix+String(path)+"#"+String(label));
                if (path.starts_with("templates/") || path.starts_with("views/"))
                    out.define(id,prefix+String(path.substr(path.find('/')+1))+"#"+String(label));
            }
            blocks.push_back({tag,id});
        } else if (!blocks.empty() && tag.starts_with("end") && tag.substr(3)==blocks.back().kind)
            blocks.pop_back();
    }

    static View start_tag(View input) {
        if (input.starts_with("-")) input.remove_prefix(1);
        while (!input.empty() && space(input.front())) input.remove_prefix(1);
        return input;
    }

    // Handlebars long comments allow independent whitespace controls on
    // either delimiter. Embedded partials may contain arbitrary braces.
    static void skip_long_comment(View& rest) {
        rest.remove_prefix(3);
        while (true) {
            auto end=rest.find("--");
            if (end==View::npos) throw Invalid{};
            rest.remove_prefix(end+1);
            if (rest.starts_with("-}}")) { rest.remove_prefix(3); return; }
            if (rest.starts_with("-~}}")) { rest.remove_prefix(4); return; }
        }
    }

    // A Liquid statement line starting with # can contain unmatched quotes.
    // It still ends at the outer delimiter when it is the final line.
    size_t close(View rest,View delimiter) const {
        bool multiline=liquid && delimiter=="%}" && start_tag(rest).starts_with("liquid");
        bool lineStart=false,comment=false;
        char quote=0;
        for (size_t i=0;i<rest.size();++i) {
            char c=rest[i];
            if (multiline && !quote) {
                if (c=='\n') { lineStart=true; comment=false; continue; }
                if (lineStart && !space(c)) { comment=c=='#'; lineStart=false; }
                if (comment && !rest.substr(i).starts_with(delimiter)) continue;
            }
            if (quote) {
                if (c=='\\') ++i;
                else if (c==quote) quote=0;
            } else if (c=='"' || c==39) quote=c;
            else if (rest.substr(i).starts_with(delimiter)) return i;
        }
        throw Invalid{};
    }

public:
    explicit Scanner(const File& input):file(input),language(template_provider(input.path)),
        base(root(input.path)),prefix(language+":"+base+"|"),liquid(language=="native-liquid"),
        partial(language=="native-handlebars" || language=="native-mustache"),
        out(input,language),lines(input.text),page(out.anchor("template")) {}

    Facts run() {
        publish();
        View rest=file.text;
        for (;;) {
            auto start=rest.find('{');
            if (start==View::npos) break;
            rest.remove_prefix(start+1);
            if (rest.empty()) break;
            auto c=rest.front();
            if ((!opaque.empty() || commentDepth) && c!='%') continue;
            if (liquid && c=='#') continue;
            if (c!='{' && (partial || (c!='%' && c!='#'))) continue;
            rest.remove_prefix(1);
            // A documentation sample can contain an incomplete tag. Check
            // only the terminator so a sample cannot swallow the end marker.
            if (!opaque.empty() && !start_tag(rest).starts_with(opaque)) continue;
            if (commentDepth && opaque.empty()) {
                auto tag=start_tag(rest);
                if (!tag.starts_with("comment") && !tag.starts_with("endcomment") &&
                    !tag.starts_with("raw")) continue;
            }
            if (language=="native-handlebars") {
                if (rest.starts_with("~!")) rest.remove_prefix(1);
                if (rest.starts_with("!--")) {
                    skip_long_comment(rest);
                    continue;
                }
            }
            bool comment=c=='#' || (partial && rest.starts_with("!")) ||
                         (liquid && c=='%' && start_tag(rest).starts_with("#"));
            View end=c=='%'?"%}":c=='#'?"#}":"}}";
            auto n=comment || !opaque.empty() || commentDepth?rest.find(end):close(rest,end);
            if (n==View::npos) throw Invalid{};
            auto body=trim(rest.substr(0,n));
            rest.remove_prefix(n+end.size());
            if (comment) continue;
            if (body.starts_with("-") || body.starts_with("~")) body=trim(body.substr(1));
            if (body.ends_with("-") || body.ends_with("~")) body=trim(body.substr(0,body.size()-1));
            if (partial) {
                if (body.starts_with(">")) include("partial",body.substr(1));
                else if (body.starts_with("#>")) include("partial",body.substr(2));
            } else if (c=='%') statement(body);
            else expression(body);
        }
        if (!opaque.empty() || commentDepth) throw Invalid{};
        return out.finish();
    }
};
}

namespace ct {
Facts scan_template(const File& file) {
    try { return templates::Scanner(file).run(); }
    catch (const symbols::Invalid&) {
        Facts failed;
        failed.errors=1;
        return failed;
    }
}
}
