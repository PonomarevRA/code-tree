#include "lisp.hpp"
#include "lisp/analyze.hpp"
#include "lisp/imports.hpp"

namespace ct::lisp {
String provider(View path) {
    auto dot=path.rfind('.');
    if (dot==View::npos) return {};
    auto ext=path.substr(dot);
    if (ext==".rkt" || ext==".rktl") return "native-racket";
    if (ext==".scm" || ext==".ss" || ext==".sld" || ext==".sls") return "native-scheme";
    if (ext==".lisp" || ext==".lsp" || ext==".cl" || ext==".el") return "native-lisp";
    if (ext==".clj" || ext==".cljs" || ext==".cljc") return "native-clojure";
    return {};
}

// Unknown suffixes need both a plausible reader prefix and a declaration
// signal. Once selected, even malformed or quoted forms stay with this reader.
bool candidate(View text) {
    text=trim(text);
    while (text.starts_with("#!") || text.starts_with("# ") || text.starts_with("#\t")) {
        auto end=text.find_first_of("\r\n");
        if (end==View::npos) return false;
        text=trim(text.substr(end));
    }
    if (text.empty() || View("(#;'`[").find(text.front())==View::npos) return false;
    // A hash comment, shebang or a name like "defined" in another
    // language is insufficient. Match a complete list head in linear time.
    for (size_t i=0;i<text.size();++i) {
        if (text[i]!='(' && text[i]!='[') continue;
        size_t begin=i+1;
        while (begin<text.size() && space(text[begin])) ++begin;
        auto end=text.find_first_of(" \t\r\n()[]{};",begin);
        if (end==View::npos) break;
        auto op=text.substr(begin,end-begin);
        if (text[end]==')' || text[end]==']' || text[end]=='}') {
            i=end;
            continue;
        }
        if (op=="defun" || op=="defn" || op=="defn-" || op.ends_with("define") ||
            op.starts_with("define/") || op.starts_with("define-") || op.starts_with("def-")) return true;
        i=end-1;
    }
    return false;
}

// Malformed files contribute no partial observations to the language profile.
profile::Evidence observations(const File& file) {
    try { return analyze(read(file.text)).evidence; }
    catch (Invalid&) { return {}; }
}

namespace {
using Location=std::pair<Id,Id>;
constexpr View loop="(let name args)";

// Keep declaration ordinals separate from output IDs. A weak parent can
// suppress its descendants without changing the lexical identity of siblings.
class Binder {
    const Analysis& data;
    const Modules& modules;
    Output out;
    String prefix;
    std::map<Location,Id> positions;
    std::vector<Id> parents,ids;
    std::set<std::pair<Id,View>> names;
    std::set<View> supported;

    String key(Id scope,View name,bool recursive=false) const {
        return prefix+std::to_string(scope)+(recursive ? ":loop:" : ":name:")+String(name);
    }

    // A case-lambda shares one node across all its supported intervals.
    void publish(Id i,const String& binding) {
        auto it=data.cases.find(i);
        if (it==data.cases.end()) {
            auto range=data.arities[i];
            out.define_range(ids[i],binding,range.min,range.max);
        } else {
            for (auto range:it->second) out.define_range(ids[i],binding,range.min,range.max);
        }
    }

    // Skip unconfirmed patterns and their descendants. Only top-level
    // procedures with explicit export evidence get a module binding.
    void declare(Id i) {
        auto& d=data.evidence.declarations[i];
        if (d.parentLine) {
            auto it=positions.find({d.parentLine,d.parentColumn});
            if (it==positions.end()) return;
            parents[i]=it->second;
        }
        if (d.weak && !supported.contains(d.rule)) return;
        auto range=data.arities[i];
        auto signature=d.name+"("+std::to_string(range.min);
        if (range.max==missing) signature+="+";
        else if (range.max!=range.min) signature+=".."+std::to_string(range.max);
        ids[i]=out.node({d.line,d.column},d.name,"function",signature+") "+d.rule);
        positions.emplace(Location{d.line,d.column},i);
        if (d.rule==loop) {
            publish(i,key(i,d.name,true));
            return;
        }
        names.emplace(parents[i],d.name);
        publish(i,key(parents[i],d.name));
        if (parents[i]!=missing || modules.module.empty()) return;
        if (modules.all) publish(i,modules.module+d.name);
        auto [begin,end]=modules.exported.equal_range(d.name);
        for (auto it=begin;it!=end;++it) publish(i,modules.module+String(it->second));
    }

    // Stop at the nearest spelling even when no arity there matches. A
    // named let is visible in its body, never among siblings or initializers.
    String lookup(Id caller,View name) {
        for (Id i=caller;;i=parents[i]) {
            if (names.contains({i,name})) return key(i,name);
            if (i==missing) break;
            auto& d=data.evidence.declarations[i];
            if (d.rule==loop && d.name==name) return key(i,name,true);
        }
        return modules.resolve(name,out);
    }

public:
    Binder(const File& file,const String& language,const Analysis& a,const Modules& m)
        :data(a),modules(m),out(file,language),prefix(language=="native-inferred"?"infer:lisp:":"lisp:local:"),
         parents(a.arities.size(),missing),ids(a.arities.size(),missing) {
        prefix+=std::to_string(file.path.size())+":"+file.path+":";
    }

    // Collect every local binding before resolving forward calls.
    Facts run() {
        for (auto& r:data.evidence.rules)
            if (r.kind=="declaration" && r.support>=2 && r.support>r.conflicts) supported.insert(r.pattern);
        for (Id i=0;i<ids.size();++i) declare(i);
        for (auto& c:data.evidence.calls) {
            auto it=positions.find({c.callerLine,c.callerColumn});
            if (it==positions.end()) continue;
            auto binding=lookup(it->second,c.name);
            if (!binding.empty()) out.use(ids[it->second],{c.line,c.column},c.name,binding,c.arity);
        }
        return out.finish();
    }
};
}

// Abort the complete file on invalid syntax or a resource limit. Masked
// inputs have no trusted module identity, so strict links remain local.
Facts scan(const File& file,String language) {
    try {
        auto tree=read(file.text);
        auto data=analyze(tree);
        Modules m;
        if (language=="native-racket" || language=="native-scheme") m=modules(tree,file.path);
        return Binder(file,language,data,m).run();
    } catch (Invalid&) {
        Facts failed;
        failed.errors=1;
        return failed;
    }
}
}
