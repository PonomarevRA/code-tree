#pragma once
#include "projects_common.hpp"

namespace ct::projects {
// A bounded JSONC reader. Unknown values are consumed structurally and dropped.
// Only path fields at their documented locations can reach the output vectors.
class Config {
    enum class Field { other,root,compiler,base,paths,targets,files,refs,ref,path,extends };
    Output& out;
    View input;
    std::string base;
    bool have_base=false,have_compiler=false,have_paths=false;

    // Accept comments in JSON whitespace positions only.
    void skip() {
        while (!input.empty()) {
            if (space(input.front())) input.remove_prefix(1);
            else if (input.starts_with("//")) input.remove_prefix(std::min(input.find_first_of("\r\n"),input.size()));
            else if (input.starts_with("/*")) { input.remove_prefix(2); through(input,"*/"); }
            else break;
        }
    }
    bool take(char c) {
        if (!input.starts_with(c)) return false;
        input.remove_prefix(1);
        return true;
    }
    // Decode one escaped UTF-16 code unit. Invalid pairs are rejected.
    unsigned hex() {
        if (input.size()<4) throw Invalid{};
        unsigned result=0;
        for (char c:input.substr(0,4)) {
            result*=16;
            if (digit(c)) result+=c-'0';
            else if (c>='a' && c<='f') result+=c-'a'+10;
            else if (c>='A' && c<='F') result+=c-'A'+10;
            else throw Invalid{};
        }
        input.remove_prefix(4);
        return result;
    }
    // Decode escapes before path validation so escaped traversal is also rejected.
    void unicode(std::string& s) {
        unsigned point=hex();
        if (point>=0xd800 && point<0xe000) {
            if (point>=0xdc00 || !input.starts_with("\\u")) throw Invalid{};
            input.remove_prefix(2);
            unsigned low=hex();
            if (low<0xdc00 || low>=0xe000) throw Invalid{};
            point=0x10000+((point-0xd800)<<10)+(low-0xdc00);
        }
        if (point<128) { s+=char(point); return; }
        int count=point<2048 ? 1 : (point<65536 ? 2 : 3);
        unsigned lead=count==1 ? 0xc0 : (count==2 ? 0xe0 : 0xf0);
        s+=char(lead | (point>>(count*6)));
        for (int i=count-1;i>=0;--i) s+=char(0x80 | ((point>>(6*i))&63));
    }
    // Long or control-bearing strings cannot be used as paths or field names.
    std::string string() {
        if (!take('"')) throw Invalid{};
        std::string value;
        bool usable=true;
        while (!input.empty()) {
            if (take('"')) return usable ? value : std::string{};
            if (value.size()>max_path) usable=false;
            bool escape=take('\\');
            if (input.empty() || static_cast<unsigned char>(input.front())<32) throw Invalid{};
            char c=input.front();
            input.remove_prefix(1);
            if (escape && c=='u') {
                unicode(value);
                if (!usable) value.clear();
            } else if (escape && View("bfnrt").find(c)!=View::npos) usable=false;
            else if (escape && c!='/' && c!='"' && c!='\\') throw Invalid{};
            else if (usable) value+=c;
        }
        throw Invalid{};
    }
    // Skip only legal primitives. A missing quote must not redirect path lookup.
    void primitive() {
        for (View kw:{"true","false","null"}) {
            if (input.starts_with(kw)) { input.remove_prefix(kw.size()); return; }
        }
        auto digits=[&] {
            if (input.empty() || !digit(input.front())) throw Invalid{};
            while (!input.empty() && digit(input.front())) input.remove_prefix(1);
        };
        take('-');
        if (!take('0')) digits();
        if (take('.')) digits();
        if (take('e') || take('E')) {
            if (!take('+')) take('-');
            digits();
        }
    }
    // Match exact schema locations. For example, plugin paths are unrelated.
    Field field(Field parent,View key) {
        if (parent==Field::root) {
            if (key=="compilerOptions") {
                if (have_compiler) throw Invalid{};
                have_compiler=true;
                return Field::compiler;
            }
            if (key=="files" || key=="include") return Field::files;
            if (key=="references") return Field::refs;
            if (key=="extends") return Field::extends;
        }
        if (parent==Field::compiler) {
            if (key=="baseUrl") {
                if (have_base) throw Invalid{};
                have_base=true;
                return Field::base;
            }
            if (key=="paths") {
                if (have_paths) throw Invalid{};
                have_paths=true;
                return Field::paths;
            }
        }
        if (parent==Field::paths && literal(key,true)) return Field::targets;
        if (parent==Field::ref && key=="path") return Field::path;
        return Field::other;
    }
    // Delay aliases until baseUrl has been parsed, regardless of key order.
    void capture(Field kind,View key,View value) {
        if (kind==Field::files) out.source(value);
        else if (kind==Field::base) base=path(out.dir,value);
        else if (kind==Field::targets && literal(value,true)) {
            if (value.find('*')!=View::npos && key.find('*')==View::npos) return;
            out.charge(key.size()+value.size()+64);
            out.result.aliases.emplace_back(key,value);
        } else if (kind==Field::path && literal(value)) {
            if (value.ends_with(".json")) out.reference(value);
            else out.reference(std::string(value)+"/tsconfig.json");
        } else if (kind==Field::extends && (value.starts_with("./") || value.starts_with("../"))) {
            if (value.ends_with(".json")) out.reference(value);
            else out.reference(std::string(value)+".json");
        }
    }
    // Parse one value, keeping only structure needed for this field.
    void parse(Field kind,View key,size_t depth,bool array=false) {
        if (depth>max_depth) throw Invalid{};
        skip();
        if (take('{')) {
            if (kind!=Field::compiler && kind!=Field::paths && kind!=Field::ref && kind!=Field::root)
                kind=Field::other;
            skip();
            while (!take('}')) {
                auto name=string();
                skip();
                if (!take(':')) throw Invalid{};
                parse(field(kind,name),name,depth+1);
                skip();
                if (take('}')) break;
                if (!take(',')) throw Invalid{};
                skip();
            }
        } else if (take('[')) {
            if (array || (kind!=Field::files && kind!=Field::refs && kind!=Field::targets && kind!=Field::extends))
                kind=Field::other;
            if (kind==Field::refs) kind=Field::ref;
            skip();
            while (!take(']')) {
                parse(kind,key,depth+1,true);
                skip();
                if (take(']')) break;
                if (!take(',')) throw Invalid{};
                skip();
            }
        } else if (input.starts_with('"')) {
            auto value=string();
            if (array || kind==Field::base || kind==Field::path || kind==Field::extends) capture(kind,key,value);
        } else primitive();
    }

public:
    Config(Output& sink,View text):out(sink),input(text) {}
    // Resolve alias targets against the declaring config, with an optional baseUrl.
    void scan() {
        skip();
        if (!input.starts_with('{')) throw Invalid{};
        parse(Field::root,{},0);
        skip();
        if (!input.empty()) throw Invalid{};
        if (!have_base) base=out.dir;
        auto& aliases=out.result.aliases;
        if (base.empty()) { aliases.clear(); return; }
        for (auto& [name,target]:aliases) {
            target=path(base,target,true);
            out.charge(target.size());
        }
        std::erase_if(aliases,[](const auto& alias){return alias.second.empty();});
    }
};
}
