#include <algorithm>
#include "documents.hpp"

namespace ct::documents {
// Markdown fragments use an ASCII-folded, punctuation-free spelling.
static String slug(View text) {
    String result;
    for (char c:trim(text)) {
        if (space(c)) result+='-';
        else if (word(c)) result+=c>='A' && c<='Z'?char(c+32):c;
    }
    return result;
}

// Resolve relative targets inside the submitted path namespace. No URL or
// filesystem access, even for links that appear to name a local resource.
static String destination(const File& file,View href) {
    if (href.empty() || href.size()>2048 || href.front()=='/' || href.find_first_of(":?\\")!=View::npos) return {};
    auto hash=href.find('#');
    auto name=href.substr(0,hash);
    auto path=fs::path(file.path);
    if (!name.empty()) path=(path.parent_path()/name).lexically_normal();
    auto key=path.generic_string();
    if (key.starts_with("../") || document_provider(key)!="native-markdown") return {};
    if (hash!=View::npos) key+="#"+slug(href.substr(hash+1));
    return "links:md:"+key;
}

// Match inline code delimiters by run length. An embedded shorter
// backtick run does not close a longer span.
static size_t backticks(View text,size_t start,size_t& width) {
    size_t end=start+1;
    while (end<text.size() && text[end]=='`') ++end;
    if (!width) width=end-start;
    else if (width==end-start) width=0;
    return end;
}

// Mask HTML comments without moving source byte offsets. Allocate scratch
// space only on affected lines. The caller computes UTF-16 positions from
// the original line, even when a comment contains supplementary characters.
static View visible_markdown(View line,bool& hidden,String& masked) {
    if (!hidden && line.find("<!--")==View::npos) return line;
    masked.assign(line);
    size_t code=0;
    for (size_t i=0;i<line.size();) {
        if (!hidden) {
            if (line[i]=='\\' && !code) { i+=2; continue; }
            if (line[i]=='`') { i=backticks(line,i,code); continue; }
            if (code || !line.substr(i).starts_with("<!--")) { ++i; continue; }
        }
        auto end=line.find("-->",hidden?i:i+4);
        hidden=end==View::npos;
        size_t next=hidden?line.size():end+3;
        std::fill(masked.begin()+i,masked.begin()+next,'\0');
        i=next;
    }
    return masked;
}

// A tab at the start of a block reaches the next four-column stop.
// An indented fence is code, so it cannot open or close a fenced block.
static bool indented_code(View raw) {
    size_t width=0;
    for (char c:raw) {
        if (c==' ') ++width;
        else if (c=='\t') return true;
        else break;
        if (width==4) return true;
    }
    return false;
}

// A closing hash run needs separating whitespace. Keep literal names like C#.
static View atx_title(View content) {
    auto end=content.find_last_not_of('#');
    if (end==View::npos) return {};
    if (space(content[end])) content=content.substr(0,end);
    return trim(content);
}

// Balance parentheses in a local path and allow spaces inside <...>.
// Escaped characters and the optional link title cannot end the path early.
static View link_path(View text,size_t& end) {
    auto start=text.find_first_not_of(" \t");
    if (start==View::npos) return {};
    bool angle=text[start]=='<';
    if (angle) ++start;
    size_t stop=View::npos;
    unsigned depth=0;
    char quote=0;
    for (size_t i=start;i<text.size();++i) {
        char c=text[i];
        if (c=='\\') { ++i; continue; }
        if (quote) {
            if (quote==c) quote=0;
        } else if (angle && stop==View::npos) {
            if (c=='>') stop=i;
        } else if (stop!=View::npos && (c=='"' || c==39)) quote=c;
        else if (c=='(') ++depth;
        else if (c==')') {
            if (depth) { --depth; continue; }
            end=i;
            return text.substr(start,(stop==View::npos ? i : stop)-start);
        } else if (!depth && stop==View::npos && space(c)) stop=i;
    }
    return {};
}

// ATX and simple Setext headings form an outline. Inline links belong to their closest section.
// Ignore fenced blocks, inline code and image destinations.
void markdown(const File& file,Output& out) {
    Lines lines(file.text);
    std::vector<std::pair<size_t,Id>> stack;
    std::unordered_map<String,size_t> seen;
    // A Setext title can occupy column one. Anchor the page immediately
    // after its first line's content, excluding both bytes of CRLF.
    auto first=View(file.text).substr(0,file.text.find_first_of("\r\n"));
    Id column=1;
    for (unsigned char c:first) if ((c&192)!=128) column+=1+(c>=240);
    Id page=out.node({1,column},file.path,"markdown-page");
    out.define(page,"links:md:"+file.path);
    char fence=0;
    size_t width=0;
    String masked;
    bool hidden=false;
    while (!lines.rest.empty()) {
        auto raw=lines.next();
        auto line=trim(raw);
        if (line.empty() || (!hidden && indented_code(raw))) continue;
        if (!hidden && (line.starts_with("```") || line.starts_with("~~~"))) {
            size_t n=0;
            while (n<line.size() && line[n]==line.front()) ++n;
            if (!fence) { fence=line.front(); width=n; }
            else if (fence==line.front() && n>=width && trim(line.substr(n)).empty()) fence=0;
            continue;
        }
        if (fence) continue;
        auto original=line;
        auto visible=visible_markdown(original,hidden,masked);
        line=visible;
        auto source=[&](View part) {
            return original.substr(size_t(part.data()-visible.data()),part.size());
        };
        size_t level=0;
        while (level<line.size() && line[level]=='#') ++level;
        bool heading=level && level<=6 && level<line.size() && space(line[level]);
        if (heading) line=atx_title(line.substr(level));
        else if (!level && !lines.rest.empty() && !line.starts_with("---")) {
            auto underline=lines.rest.substr(0,lines.rest.find('\n'));
            auto rule=trim(underline);
            if (!indented_code(underline) && !rule.empty() && (rule.front()=='=' || rule.front()=='-') &&
                rule.find_first_not_of(rule.front())==View::npos) {
                level=rule.front()=='='?1:2;
                heading=true;
                lines.next();
            }
        }
        if (heading) {
            String title;
            auto label=line;
            if (visible.data()!=original.data()) {
                title.assign(line);
                std::erase(title,'\0');
                label=trim(title);
            }
            if (label.empty() || label.size()>1024) continue;
            while (!stack.empty() && stack.back().first>=level) stack.pop_back();
            auto pos=lines.location(source(line));
            Id id=out.node(pos,label,"heading");
            out.child(stack.empty()?page:stack.back().second,id,pos,label);
            auto fragment=slug(label);
            auto occurrence=seen[fragment]++;
            if (occurrence) fragment+="-"+std::to_string(occurrence);
            out.define(id,"links:md:"+file.path+"#"+fragment);
            stack.emplace_back(level,id);
        }
        size_t code=0;
        bool link=false;
        for (size_t i=0;i+1<line.size();++i) {
            if (!code && line[i]=='\\') { ++i; continue; }
            if (line[i]=='`') { i=backticks(line,i,code)-1; continue; }
            if (code) continue;
            if (line[i]=='[') link=!i || line[i-1]!='!';
            if (!link || line[i]!=']' || line[i+1]!='(') continue;
            size_t close=View::npos;
            auto href=link_path(line.substr(i+2),close);
            if (close==View::npos) break;
            close+=i+2;
            if (href.find('\0')!=View::npos) continue;
            if (auto key=destination(file,href);!key.empty())
                out.use(stack.empty()?page:stack.back().second,lines.location(source(href)),href,key);
            link=false;
            i=close;
        }
    }
}

// Advance through a quoted Go template argument. Raw strings do not
// interpret backslashes. Delimiters in any literal are ordinary data.
static size_t quoted_end(View text,size_t start) {
    auto quote=text[start];
    for (size_t i=start+1;i<text.size();++i) {
        if (text[i]==quote) return i+1;
        if (text[i]=='\\' && quote!='`') ++i;
    }
    throw Invalid{};
}

// Consume one Go template action. A template comment ends only after
// the block terminator, so braces inside it cannot start another action.
static View helm_action(View& rest) {
    if (rest.starts_with('-')) rest.remove_prefix(1);
    while (!rest.empty() && space(rest.front())) rest.remove_prefix(1);
    if (rest.starts_with("/*")) {
        auto end=rest.find("*/",2);
        if (end==View::npos) throw Invalid{};
        rest.remove_prefix(end+2);
        while (!rest.empty() && space(rest.front())) rest.remove_prefix(1);
        if (rest.starts_with('-')) rest.remove_prefix(1);
        if (!rest.starts_with("}}")) throw Invalid{};
        rest.remove_prefix(2);
        return {};
    }
    for (size_t i=0;i<rest.size();) {
        auto c=rest[i];
        if (c=='"' || c=='`' || c==39) i=quoted_end(rest,i);
        else if (rest.substr(i).starts_with("}}")) {
            auto body=trim(rest.substr(0,i));
            rest.remove_prefix(i+2);
            return body;
        } else ++i;
    }
    throw Invalid{};
}

// Only identifiers and literal helper names become facts. Ignore quoted
// strings, template comments and all evaluated or dynamically computed names.
void helm(const File& file,Output& out) {
    auto root=chart_root(file.path);
    Lines lines(file.text);
    Id current=out.anchor("helm-template");
    std::vector<Id> parents;
    while (!lines.rest.empty()) {
        auto open=lines.rest.find("{{");
        if (open==View::npos) break;
        lines.rest.remove_prefix(open+2);
        auto action=helm_action(lines.rest);
        if (action.empty()) continue;
        auto cmd=action.substr(0,action.find_first_of(" \t\r\n"));
        if (cmd=="end" && !parents.empty()) { current=parents.back(); parents.pop_back(); }
        if (cmd=="define" || cmd=="block" || cmd=="if" || cmd=="range" || cmd=="with") parents.push_back(current);
        while (!action.empty()) {
            char c=action.front();
            if (c=='"' || c=='`' || c==39) {
                action.remove_prefix(quoted_end(action,0));
                continue;
            }
            bool chart=action.starts_with(".Chart.");
            if (chart || action.starts_with(".Values.")) {
                size_t start=chart?7:8;
                size_t n=start;
                while (n<action.size() && (word(action[n]) || action[n]=='.')) ++n;
                auto path=action.substr(start,n-start);
                if (!path.empty() && path.size()<=1024) {
                    String key(path);
                    if (chart && key.front()>='A' && key.front()<='Z') key.front()+=32;
                    String prefix=chart?"reads:chart:":"reads:values:";
                    out.use(current,lines.location(path),path,prefix+root+":"+key);
                }
                action.remove_prefix(n);
                continue;
            }
            if (!word(c)) { action.remove_prefix(1); continue; }
            size_t n=1;
            while (n<action.size() && word(action[n])) ++n;
            auto op=action.substr(0,n);
            action=trim(action.substr(n));
            if (op!="define" && op!="block" && op!="include" && op!="template") continue;
            if (!action.starts_with('"')) continue;
            auto end=quoted_end(action,0)-1;
            if (end>512) { action.remove_prefix(end+1); continue; }
            auto name=action.substr(1,end-1);
            action.remove_prefix(end+1);
            if (name.empty() || name.find('\\')!=View::npos) continue;
            auto key="includes:helm:"+root+":"+String(name);
            auto pos=lines.location(name);
            if (op=="define" || op=="block") {
                current=out.node(pos,name,"helm-helper");
                out.define(current,key);
            } else out.use(current,pos,name,key);
        }
    }
}
}
