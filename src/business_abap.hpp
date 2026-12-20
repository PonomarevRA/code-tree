#pragma once
#include "business_tokens.hpp"

namespace ct::business {
// Accept only an explicit technical function name inside CALL FUNCTION '...'.
// Computed names, free text and escaped strings never enter declarations.
inline View abap_symbol(const Token& t) {
    if (t.word) return t.raw;
    if (t.raw.size()<3 || t.raw.size()>66 || t.raw.front()!='\'') return {};
    auto name=t.raw.substr(1,t.raw.size()-2);
    if (!letter(name.front())) return {};
    for (char c:name) if (!part(c)) return {};
    return name;
}

class Abap {
    const Tokens& ts;
    Output& out;
    String forms;
    String owner,report;
    Id caller=UINT32_MAX,program=UINT32_MAX;
    bool definition=false,public_section=false;
    Names public_static;

    // A static method can be exported only by an explicit public class definition.
    void function(size_t i,View kind,const String& prefix) {
        if (!ts.word(i)) return;
        caller=out.node(ts[i],ts[i].raw,kind);
        out.declare(caller,prefix+ts[i].key);
        if (kind=="form" && !report.empty())
            out.declare(caller,"abap:program:"+report+":"+ts[i].key);
        if (kind=="method" && public_static.contains(owner+":"+ts[i].key))
            out.declare(caller,"abap:static:"+owner+":"+ts[i].key);
    }

    // ABAP statements are terminated by a period. Dynamic targets stay unknown.
    void references(size_t i,size_t end) {
        static const Names syntax{"data","final","symbol","where","if","elseif","while","check",
            "assert","cond","switch","value","ref","conv","new","reduce","cast","exact","filter",
            "corresponding","for","let","case","into","using","from","in","with"};
        if (ts.at(i)=="perform" && ts.word(i+1)) {
            auto& name=ts[i+1];
            String key=forms+name.key;
            if (ts.at(i+2)=="in" && ts.at(i+3)=="program")
                key=ts.word(i+4) ? "abap:program:"+ts[i+4].key+":"+name.key : "";
            out.site(caller,name,name.raw,key);
        }
        if (ts.at(i)=="call" && ts.at(i+1)=="function" && ts.literal(i+2)) {
            auto& arg=ts[i+2];
            auto name=abap_symbol(arg);
            if (!name.empty()) out.site(caller,arg,name,"abap:function:"+fold(name));
        }
        for (size_t j=i;j<end;++j) {
            if (!ts.word(j)) continue;
            bool explicit_call=ts.at(i)=="call" && ts.at(i+1)=="method" &&
                (j==i+2 || (j==i+4 && (ts.at(j-1)=="->" || ts.at(j-1)=="=>")));
            if (!explicit_call && ts.at(j+1)!="(") continue;
            if (!explicit_call && ts.at(j-1)!="=>" && ts.at(j-1)!="->" && syntax.contains(ts[j].key))
                continue;
            if (ts.at(j+1)=="->" || ts.at(j+1)=="=>") continue;
            String key;
            if (ts.at(j-1)=="=>" && ts.word(j-2))
                key="abap:static:"+ts[j-2].key+":"+ts[j].key;
            else if (!owner.empty() && (ts.at(j-1)!="->" || ts.at(j-2)=="me"))
                key="abap:method:"+out.path()+":"+owner+":"+ts[j].key;
            else if (ts.at(j-1)!="->") continue;
            out.site(caller,ts[j],ts[j].raw,key);
        }
    }

    // Keep report statements, subroutines, function modules and class methods
    // in separate lookup scopes. No fallback to methods with the same name.
    void statement(size_t i,size_t end) {
        auto k=ts.at(i);
        if ((k=="report" || k=="program") && ts.word(i+1)) {
            report=ts[i+1].key;
            program=caller=out.node(ts[i+1],ts[i+1].raw,"program");
        } else if (k=="class" && ts.word(i+1) && ts.at(i+3)!="deferred") {
            owner=ts[i+1].key;
            if (owner.size()>128) throw Invalid{};
            definition=ts.at(i+2)=="definition";
            public_section=false;
        } else if (k=="endclass") {
            owner.clear();
            definition=false;
            caller=program;
        } else if (definition) {
            if (ts.at(i+1)=="section") public_section=k=="public";
            if (public_section && k=="class" && ts.at(i+1)=="-" && ts.at(i+2)=="methods") {
                // CLASS-METHODS: a, b, c. Parenthesized parameters cannot
                // introduce another method in the declaration chain.
                bool chain=ts.at(i+3)==":";
                for (size_t j=i+3+chain;j<end;j=ts.next(j)) {
                    if (!ts.word(j)) break;
                    public_static.insert(owner+":"+ts[j].key);
                    if (!chain) break;
                    while (j<end && ts.at(j)!=",") j=ts.next(j);
                }
            }
        } else if (k=="function") function(i+1,"function","abap:function:");
        else if (k=="form") function(i+1,"form",forms);
        else if (k=="method" && !owner.empty()) {
            String prefix="abap:method:"+out.path()+":"+owner+":";
            // Interface implementations have qualified names. Do not expose
            // them as an unqualified member or under the interface type name.
            if (ts.word(i+1) && ts.at(i+2)=="~" && ts.word(i+3)) {
                caller=out.node(ts[i+3],ts[i+3].raw,"method");
                out.declare(caller,prefix+ts[i+1].key+"~"+ts[i+3].key);
            } else function(i+1,"method",prefix);
        }
        else if (k=="endfunction" || k=="endform" || k=="endmethod") caller=program;
        else if (caller!=UINT32_MAX) references(i,end);
    }
public:
    Abap(const Tokens& input,Output& result):ts(input),out(result),forms("abap:form:"+out.path()+":") {}

    // Skip paired groups when locating a statement's terminating period.
    void run() {
        for (size_t i=0;i<ts.size();) {
            auto end=ts.until(i,".");
            if (end==ts.size()) throw Invalid{};
            if (i<end) statement(i,end);
            i=end+1;
        }
    }
};
}
