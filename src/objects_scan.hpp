#pragma once
#include "methods.hpp"
#include "objects_access.hpp"
#include "objects.hpp"

namespace ct::objects {
// Extend the existing method nodes at their original coordinates. Class,
// interface and field nodes are appended so lexical IDs never move.
class Scanner : public Expressions {
    Facts& facts;
    Methods* methods;
    std::unordered_map<uint64_t,Id> existing;

    Id node(Index name,View kind,const String& display) {
        const auto& t=tokens[name];
        charge(display.size()+file.path.size()+t.text.size()+64);
        auto id=Id(facts.nodes.size());
        facts.nodes.push_back({file.path,t.line,t.column,String(t.text),String(kind),display,
                               java ? "native-java" : "native-typescript"});
        return id;
    }

    // Skip complete annotations, including qualified names and arguments.
    Index annotation(Index i) const {
        if (at(i)!="@" || !word(i+1)) return i;
        dotted(++i);
        return at(i)=="(" ? next(i) : i;
    }

    // Defaults differ by language and declaration context. A Java interface
    // method is public unless explicitly private.
    Id modifiers(Index& i,Id initial) const {
        static const Names list{"public","private","protected","readonly","static","final",
            "abstract","async","default","native","strictfp","synchronized","sealed","transient",
            "volatile","override","declare","export"};
        Id flags=initial;
        for (;;) {
            auto j=annotation(i);
            if (i!=j) { i=j; continue; }
            auto m=at(i);
            if (!list.contains(m) || at(i+1)=="(" || at(i+1)==":") return flags;
            if (m=="public") flags&=~internal;
            if (m=="private") flags|=hidden;
            if (m=="protected") flags|=subclass;
            if (m=="final") flags|=sealed;
            if (m=="static") flags|=shared;
            if (m=="abstract") flags|=deferred;
            ++i;
        }
    }

    // Named TS parameter properties also declare fields on the containing type.
    void add_field(const Owner& owner,Index name,Id flags,const String& result) {
        auto id=node(name,"field",owner.display+"."+String(at(name)));
        declare({field|flags,id,owner.key,result});
    }

    // Count required, optional and variadic parameters. Preserve untyped
    // parameter bindings to prevent accidental capture of a class member.
    void parameters(const Owner& owner,Index open,bool constructor,Declaration& d,Variables& vars) {
        auto end=tokens[open].mate;
        bool rest=false;
        for (Index i=open+1;i<end;) {
            Index start=i;
            auto flags=modifiers(start,0);
            auto name=start;
            String result;
            if (java) {
                result=nominal(name);
                if (at(name)=="...") { ++name; rest=true; }
                while (at(name)=="[") name=next(name);
            } else {
                if (at(name)=="...") { ++name; rest=true; }
                Index colon=name+1+(at(name+1)=="?");
                if (at(colon)==":") result=nominal(++colon);
            }
            if (word(name) && name<end) {
                charge(result.size()+32);
                vars[at(name)]={result};
                if (!java && constructor && start>i) {
                    for (Index j=i;j<start;j=next(j)) {
                        if (at(j)=="private" || at(j)=="public" || at(j)=="protected" || at(j)=="readonly") {
                            add_field(owner,name,flags,result);
                            break;
                        }
                    }
                }
            }
            bool optional=!java && at(name+1)=="?";
            while (i<end && at(i)!=",") {
                if (at(i)=="=") optional=true;
                auto after=angles(i);
                i=after==i ? next(i) : after;
            }
            if (!rest && !optional) ++d.low;
            ++d.high;
            ++i;
        }
        if (rest) d.high=missing;
    }

    // Only a complete single return has an inferred nominal type. A second
    // branch, chained call or composite expression invalidates the inference.
    String inferred(Index begin,Index end,const Owner& owner) const {
        if (at(begin)!="return" || begin+1>=end || tokens[begin].line!=tokens[begin+1].line) return {};
        Index i=begin+1;
        String key;
        if (at(i)=="this") { ++i; key=owner.key; }
        else if (at(i)=="new") {
            key=nominal(++i,true);
            if (at(i)!="(") return {};
            i=next(i);
        }
        if (at(i)==";") ++i;
        return i==end ? key : String{};
    }

    // Use lexical node coordinates for ordinary methods. Add missing abstract
    // TS signatures only where the declaration itself is the callable API.
    Index routine(const Owner& owner,Index name,Index open,Id flags,String result,Index end) {
        auto j=next(open);
        bool typed=!java && at(j)==":";
        if (typed) {
            if (at(j+1)=="{") j=next(j+1);
            else result=nominal(++j);
        }
        if (java && at(j)=="throws") {
            while (j<end && at(j)!="{" && at(j)!=";") j=next(j);
        }
        bool implementation=at(j)=="{" && j<end;
        auto& t=tokens[name];
        auto pos=existing.find(location(t.line,t.column));
        bool signature=!java && !implementation && owner.id!=missing &&
                       ((owner.flags&contract) || (flags&deferred));
        if (!implementation) flags|=deferred;
        auto after=implementation || at(j)==";" ? next(j) : j;
        if (pos==existing.end() && !signature) return after;
        Variables vars;
        bool constructor=at(name)==(java ? at_owner(owner) : View("constructor"));
        Declaration d{method|flags,missing,owner.key,std::move(result)};
        parameters(owner,open,constructor,d,vars);
        if (pos!=existing.end()) d.id=pos->second;
        else d.id=node(name,"method",owner.display+"."+String(t.text)+"("+std::to_string(d.low)+")");
        if (implementation) {
            if (!java && !typed && at(name-1)!="async" && at(name-2)!="async")
                d.result=inferred(j+1,tokens[j].mate,owner);
            auto analyze=[&]{ body(owner,d.id,j+1,tokens[j].mate,std::move(vars),flags&shared); };
            if (methods) {
                auto range=MethodRange::span(tokens[j],tokens[tokens[j].mate]);
                std::unordered_set<String> unused;
                methods->collect(d.id,range,accesses,unused,budget,analyze,&access_count,owner.id);
            } else analyze();
        }
        if (!constructor) declare(d);
        return after;
    }

    static View at_owner(const Owner& owner) {
        return View(owner.display).substr(owner.display.rfind('.')+1);
    }

    // Parse a single member prefix. Skip complete initializers so calls inside
    // field values cannot be published as methods.
    Index member(const Owner& owner,Index i,Index end) {
        Id flags=modifiers(i,java && !(owner.flags&contract) ? internal : 0);
        i=angles(i);
        if (!word(i)) return next(i);
        if (at(i)=="class" || at(i)=="interface" || at(i)=="record" || at(i)=="enum") {
            while (i<end && at(i)!="{" && at(i)!=";") i=next(i);
            return next(i);
        }
        String result;
        Index name=i;
        if (java && at(i+1)!="(") {
            result=nominal(name);
            while (at(name)=="[") name=next(name);
        }
        if (!word(name) || name>=end) return next(name);
        auto j=angles(name+1);
        if (!java && (at(j)=="?" || at(j)=="!")) ++j;
        if (at(j)=="(") return routine(owner,name,j,flags,result,end);
        if (!java && at(j)==":") result=nominal(++j);
        if (!java && at(j)=="=" && at(j+1)=="new" && result.empty()) {
            Index init=j+2;
            result=nominal(init,true);
            if (at(init)!="(" || at(next(init))==".") result.clear();
        }
        if (at(j)=="=" || at(j)==";" || j==end || at(j)=="," ||
            (!java && j<end && tokens[j].line>tokens[j-1].line)) add_field(owner,name,flags,result);
        while (j<end && at(j)!=";") {
            if (!java && word(j) && tokens[j].line>tokens[j-1].line && at(j-1)!="=") return j;
            j=next(j);
        }
        return j+1;
    }

    // Keep base declarations as symbolic references until all files have been
    // added. The location identifies each distinct type in a comma list.
    Index type_body(Index keyword,Index end,Id flags,bool exported,bool fallback) {
        auto name=keyword+1;
        auto start=angles(name+1);
        Index open=start;
        while (open<end && at(open)!="{" && at(open)!=";") open=next(open);
        if (at(open)!="{") return next(open);
        auto key=local(at(name));
        String display=java ? key.substr(2) : String(at(name));
        auto id=node(name,at(keyword),display);
        if (at(keyword)=="interface") flags|=contract|deferred;
        Owner owner{id,flags,key,display};
        declare({type|flags,id,key,{}});
        if (exported) declare({alias,missing,"E:"+module+"#"+(fallback ? "default" : String(at(name))),key});
        for (auto j=start;j<open;) {
            if (at(j)!="extends" && at(j)!="implements") break;
            Id relation=at(j)=="implements" ? implements : parent;
            do {
                auto pos=++j;
                if (!word(pos)) break;
                auto base=nominal(j);
                if (!base.empty() && (at(j)=="," || at(j)=="implements" || j==open))
                    declare({relation,id,base,String(at(pos)),tokens[pos].line,tokens[pos].column});
            } while (j<open && at(j)==",");
        }
        for (Index i=open+1;i<tokens[open].mate;) {
            auto after=member(owner,i,tokens[open].mate);
            i=after>i ? after : next(i);
        }
        return next(open);
    }

public:
    Scanner(const File& f,Facts& data,const Project& project,Methods* cache,const ScriptArrows& arrows):
        Expressions(f,project,cache,arrows),facts(data),methods(cache) {}

    // Declarations precede access rows, enabling an index pass without decoding
    // every reference. Both sections contain owned names and integer facts only.
    void run() {
        for (Id i=0;i<facts.nodes.size();++i) {
            auto& n=facts.nodes[i];
            existing.emplace(location(n.line,n.column),i);
        }
        header();
        load_calls(facts.references);
        for (Index i=0;i<tokens.size();) {
            if (!java && at(i)=="export") es_export(i+1);
            Index j=i;
            Id flags=modifiers(j,java ? internal : 0);
            if ((at(j)=="class" || at(j)=="interface") && word(j+1)) {
                i=type_body(j,tokens.size(),flags,!java && at(i)=="export",at(i+1)=="default");
            } else if (!java && at(j)=="function" && word(j+1) && at(angles(j+2))=="(") {
                i=routine({},j+1,angles(j+2),flags,{},tokens.size());
            } else i=next(j);
        }
        Writer out;
        out.text(declarations.data);
        out.data+=accesses.data;
        facts.objects=std::move(out.data);
    }
};
}
