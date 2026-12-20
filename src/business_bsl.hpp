#pragma once
#include "business_sdbl.hpp"

namespace ct::business {
// Only names under the common-module directory are globally callable. A
// document or catalog often has an identically named Ext/Module.bsl file.
inline String common_module(View path) {
    auto lower=fold(path);
    for (View marker:{"commonmodules/","общиемодули/"}) {
        size_t start=lower.find(marker);
        if (start==none || (start && lower[start-1]!='/')) continue;
        View tail=View(lower).substr(start+marker.size());
        auto split=tail.find('/');
        if (split==none && tail.ends_with(".bsl")) return String(tail.substr(0,tail.size()-4));
        if (split!=none && (tail.substr(split)=="/ext/module.bsl" || tail.substr(split)=="/module.bsl"))
            return String(tail.substr(0,split));
    }
    return {};
}

// OneScript packages commonly group peers below Модули and Классы. Scope
// their exports by parent path so two unrelated applications cannot collide.
struct Scope {
    String local,module,classes,exported;
    Names variables;
    explicit Scope(const File& file):local("bsl:file:"+file.path+":") {
        auto path=fold(file.path);
        if (path.ends_with(".bsl")) {
            module="bsl:module:";
            auto name=common_module(path);
            if (!name.empty()) exported=module+name+":";
            return;
        }
        View full=path;
        auto leaf=full.rfind('/')+1;
        auto name=full.substr(leaf,full.size()-leaf-3);
        auto dir=leaf ? full.substr(0,leaf-1) : View{};
        auto start=dir.rfind('/')+1;
        auto base=dir.substr(start);
        bool library=base=="модули" || base=="modules";
        bool type=base=="классы" || base=="classes";
        String root(library || type ? dir.substr(0,start) : full.substr(0,leaf));
        module="os:module:"+root+":";
        classes="os:class:"+root+":";
        if (library || type) exported=(library ? module : classes)+String(name)+":";
    }
};

// A declaration can introduce several variables. EXPORT belongs to its
// individual module variable and does not end the declaration list.
inline void variables(const Tokens& ts,size_t i,Names& names) {
    while (ts.word(i)) {
        names.insert(ts[i].key);
        ++i;
        if (ts.at(i)=="экспорт" || ts.at(i)=="export") ++i;
        if (ts.at(i)!=",") break;
        ++i;
    }
}

// Parameter annotations and their values precede the optional Val keyword.
// Walk only top-level commas so annotation arguments cannot bind local names.
inline void parameters(const Tokens& ts,size_t open,Names& names) {
    if (open==none) return;
    size_t end=ts[open].close;
    for (size_t i=open+1;i<end;++i) {
        while (ts.at(i)=="&" && ts.word(i+1)) {
            i+=2;
            if (ts.at(i)=="(") i=ts.next(i);
        }
        if (ts.at(i)=="знач" || ts.at(i)=="val") ++i;
        if (ts.word(i)) names.insert(ts[i].key);
        while (i<end && ts.at(i)!=",") i=ts.next(i);
    }
}

// Only an unchained constructor assignment establishes a receiver type.
inline size_t assigned_type(const Tokens& ts,size_t i,size_t end) {
    if ((ts.at(i+2)!="новый" && ts.at(i+2)!="new") || !ts.word(i+3)) return none;
    size_t after=ts.at(i+4)=="(" ? ts.next(i+4) : i+4;
    return after>=end || ts.at(after)==";" ? i+3 : none;
}

// A comparison shares the assignment operator. Restrict assignments to
// statement boundaries so conditions cannot change an inferred receiver.
inline bool starts_statement(const Tokens& ts,size_t i,size_t begin) {
    static const Names boundaries{";",":","тогда","then","иначе","else","цикл","do",
        "попытка","try","исключение","except"};
    return i==begin || (i>begin && boundaries.contains(ts[i-1].key));
}

// Collapse only parentheses enclosing the whole literal. A comparison,
// concatenation or extra argument is insufficient evidence for a static query.
inline void embedded_query(const Tokens& ts,size_t i,Id caller,const Names& queries,
                           size_t begin,size_t end,Output& out) {
    View raw=ts[i].raw;
    if (raw.size()<3 || raw.front()!='"') return;
    size_t left=i,right=i+1;
    bool constructor=false;
    while (left>begin && ts.at(left-1)=="(" && ts.next(left-1)==right+1) {
        --left;
        ++right;
        if (left>=begin+2 && (ts.at(left-1)=="запрос" || ts.at(left-1)=="query") &&
            (ts.at(left-2)=="новый" || ts.at(left-2)=="new")) {
            constructor=true;
            break;
        }
    }
    if (!constructor) {
        if (left<begin+4 || !starts_statement(ts,left-4,begin) || ts.at(left-1)!="=" ||
            (ts.at(left-2)!="текст" && ts.at(left-2)!="text") || ts.at(left-3)!="." ||
            !queries.contains(ts[left-4].key) || (right<end && ts.at(right)!=";")) return;
    }
    Tokens body(raw.substr(1,raw.size()-2),Dialect::embedded,ts[i].line,ts[i].column+1);
    if (body.at(0)=="выбрать" || body.at(0)=="select") QueryPacket(body,out).run(caller);
}

// Module and local names shadow imported receivers throughout the procedure.
// Class inference accepts a single direct assignment. Reassignments are opaque.
struct Receivers {
    Names shadows;
    std::unordered_map<String,size_t> instances;
    std::unordered_map<size_t,size_t> constructed;

    Receivers(const Tokens& ts,const Scope& scope,size_t open,size_t begin,size_t end) {
        parameters(ts,open,shadows);
        for (size_t i=begin;i<end;++i) {
            if (!ts.word(i) || ts.at(i-1)==".") continue;
            auto k=ts.at(i);
            if (k=="перем" || k=="var") variables(ts,i+1,shadows);
            if (k=="для" || k=="for") {
                size_t name=i+1+(ts.at(i+1)=="каждого" || ts.at(i+1)=="each");
                if (ts.word(name)) shadows.insert(ts[name].key);
            }
            // Record the operator position of a direct New T(...).method.
            if (!scope.classes.empty() && (k=="новый" || k=="new") &&
                ts.word(i+1) && ts.at(i+2)=="(") {
                size_t dot=ts.next(i+2);
                if (ts.at(dot)==".") constructed.emplace(dot+1,i+1);
            }
            if (ts.at(i+1)!="=" || !starts_statement(ts,i,begin)) continue;
            shadows.insert(ts[i].key);
            if (scope.classes.empty()) continue;
            auto [entry,added]=instances.emplace(ts[i].key,assigned_type(ts,i,end));
            if (!added) entry->second=none;
        }
    }

    // A chained or shadowed receiver cannot fall back to a common module.
    String key(const Tokens& ts,const Scope& scope,size_t i) const {
        if (ts.at(i-1)!=".") return scope.local+ts[i].key;
        if (auto t=constructed.find(i);t!=constructed.end())
            return scope.classes+ts[t->second].key+":"+ts[i].key;
        if (i<2 || !ts.word(i-2) || ts.at(i-3)==".") return {};
        auto& receiver=ts[i-2].key;
        auto type=instances.find(receiver);
        if (type!=instances.end() && type->second<i-2)
            return scope.classes+ts[type->second].key+":"+ts[i].key;
        if (shadows.contains(receiver) || scope.variables.contains(receiver)) return {};
        if (receiver=="этотобъект" || receiver=="thisobject") return scope.local+"self:"+ts[i].key;
        return scope.module+receiver+":"+ts[i].key;
    }
};

// Track query values in source order. A later assignment invalidates the
// previous type. Dynamic expressions are never passed to the query lexer.
inline void bsl_body(const Tokens& ts,Output& out,Id caller,const Scope& scope,
                     size_t open,size_t begin,size_t end) {
    static const Names skip{"если","иначеесли","пока","для","возврат","новый","и","или","не",
        "if","elsif","while","for","return","new","and","or","not"};
    Receivers bindings(ts,scope,open,begin,end);
    Names queries;
    for (size_t i=begin;i<end;++i) {
        if (ts.word(i) && ts.at(i+1)=="=" && starts_statement(ts,i,begin)) {
            auto type=ts.at(assigned_type(ts,i,end));
            if (type=="запрос" || type=="query") queries.insert(ts[i].key);
            else queries.erase(ts[i].key);
        }
        if (ts.literal(i)) {
            embedded_query(ts,i,caller,queries,begin,end,out);
            continue;
        }
        if (!ts.word(i) || ts.at(i+1)!="(" || skip.contains(ts[i].key) ||
            ts.at(i-1)=="новый" || ts.at(i-1)=="new" || ts.at(i-1)=="&") continue;
        out.site(caller,ts[i],ts[i].raw,bindings.key(ts,scope,i),ts.arity(i+1));
    }
}

// Statements outside procedures belong to one file-level script entry point.
// Attributes and variable declarations alone do not create an entry point.
inline void script(const Tokens& ts,Output& out,Id& entry,const Scope& scope,size_t begin,size_t end) {
    for (size_t i=begin;i<end;++i) {
        if (!ts.word(i) || ts.at(i-1)=="&") continue;
        bool call=ts.at(i+1)=="(";
        bool query=(ts.at(i)=="текст" || ts.at(i)=="text") && ts.at(i+1)=="=";
        if (!call && !query) continue;
        if (entry==UINT32_MAX) entry=out.node(ts[i],"<script>","script");
        bsl_body(ts,out,entry,scope,none,begin,end);
        return;
    }
}

// Match the two supported keyword spellings and use explicit end markers.
inline void bsl(const File& file,const Tokens& ts,Output& out) {
    Scope scope(file);
    Id entry=UINT32_MAX;
    size_t start=0;
    for (size_t i=0;i<ts.size();++i) {
        if (ts.at(i-1)==".") continue;
        if (ts.at(i)=="перем" || ts.at(i)=="var") variables(ts,i+1,scope.variables);
        bool function=ts.at(i)=="функция" || ts.at(i)=="function";
        if (!function && ts.at(i)!="процедура" && ts.at(i)!="procedure") continue;
        script(ts,out,entry,scope,start,i);
        if (!ts.word(i+1) || ts.at(i+2)!="(") throw Invalid{};
        auto& name=ts[i+1];
        size_t open=i+2,begin=ts.next(open);
        bool exported=ts.at(begin)=="экспорт" || ts.at(begin)=="export";
        if (exported) ++begin;
        size_t end=begin;
        while (end<ts.size()) {
            if (ts.at(end-1)==".") { ++end; continue; }
            auto k=ts.at(end);
            if (k=="функция" || k=="function" || k=="процедура" || k=="procedure")
                throw Invalid{};
            if (k=="конецфункции" || k=="endfunction" || k=="конецпроцедуры" || k=="endprocedure") {
                if (function!=(k=="конецфункции" || k=="endfunction")) throw Invalid{};
                break;
            }
            ++end;
        }
        if (end==ts.size()) throw Invalid{};
        Id id=out.node(name,name.raw,function ? "function" : "procedure");
        Id low=ts.arity(open,true),high=ts.arity(open);
        out.declare(id,scope.local+name.key,low,high);
        if (exported) out.declare(id,scope.local+"self:"+name.key,low,high);
        if (exported && !scope.exported.empty()) out.declare(id,scope.exported+name.key,low,high);
        bsl_body(ts,out,id,scope,open,begin,end);
        i=end;
        start=end+1;
    }
    script(ts,out,entry,scope,start,ts.size());
}
}
