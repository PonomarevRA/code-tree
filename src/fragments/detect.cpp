#include "fragments/detect.hpp"
#include <initializer_list>

namespace ct::fragments {
namespace {
using View=std::string_view;
using Choices=std::initializer_list<View>;
constexpr size_t max_text=16*1024, max_context=256;
constexpr View spaces=" \t\r\n";
constexpr Detection unknown{"unknown",0,"insufficient_evidence"};

// Fold syntax in bounded scratch space. Parsers still receive the original
// bytes, so whitespace folding cannot change their source coordinates.
View fold(View input,char* buffer) {
    size_t n=0;
    bool space=false;
    for (char c:input) {
        if (spaces.find(c)!=View::npos) {
            space=n!=0;
            continue;
        }
        if (space) buffer[n++]=' ';
        space=false;
        buffer[n++]=c>='A' && c<='Z'?char(c+32):c;
    }
    return {buffer,n};
}

// All keyword and API comparisons below operate on folded text.
bool word(char c) {
    return (c>='a' && c<='z') || (c>='0' && c<='9') || c=='_' || static_cast<unsigned char>(c)>=128;
}

// Alternatives are short, fixed signatures from the dialect rules.
bool starts(View s,Choices choices) {
    for (auto choice:choices) if (s.starts_with(choice)) return true;
    return false;
}

// Find evidence that may occur inside a clause or nested expression.
bool contains(View s,Choices choices) {
    for (auto choice:choices) if (s.find(choice)!=View::npos) return true;
    return false;
}

// Require a full name at the call site. In particular "somewhere" does
// not identify a LINQ Where call.
bool api(View context,Choices choices) {
    for (auto name:choices) {
        if (!context.ends_with(name)) continue;
        auto pos=context.size()-name.size();
        if (!pos || !word(context[pos-1])) return true;
    }
    return false;
}

// Position zero denotes a caller-supplied API name or an assignment.
struct Call {
    View name;
    unsigned argument=0;
};

// Walk the bounded suffix backwards. A comma in a quoted pattern or
// nested call must not change the argument position of the next literal.
Call call_site(View prefix) {
    unsigned argument=0;
    if (prefix.ends_with(',')) {
        unsigned depth=0;
        char quote=0;
        argument=1;
        for (size_t i=prefix.size();i;) {
            char c=prefix[--i];
            if (c=='"' || c=='\'' || c=='\x60') {
                size_t start=i;
                while (start && prefix[start-1]=='\\') --start;
                if ((i-start)%2) continue;
                if (!quote) quote=c;
                else if (quote==c) quote=0;
            } else if (quote) continue;
            else if (c==')' || c==']' || c=='}') ++depth;
            else if (depth && (c=='(' || c=='[' || c=='{')) --depth;
            else if (!depth && c==',') ++argument;
            else if (!depth && c=='(') {
                prefix=prefix.substr(0,i);
                break;
            } else if (!depth && (c==';' || c=='[' || c=='{')) return {};
        }
        if (prefix.ends_with(',')) return {};
    } else if (prefix.ends_with('(') || prefix.ends_with('=')) {
        if (prefix.ends_with('(')) argument=1;
        prefix.remove_suffix(1);
    }
    if (prefix.ends_with(' ')) prefix.remove_suffix(1);
    // Dapper Query<T> and similar generic APIs end in type arguments.
    if (prefix.ends_with('>')) {
        auto pos=prefix.rfind('<');
        if (pos!=View::npos) prefix=prefix.substr(0,pos);
    }
    return {prefix,argument};
}

enum class RegexRole { unrelated, pattern, data };

// .NET Regex methods take the pattern second. Python re and constructors
// take it first. Suppress data arguments even if they look like code.
RegexRole regex_role(Call call) {
    unsigned position=1;
    if (api(call.name,{"regex.ismatch","regex.match","regex.matches","regex.replace","regex.split"}))
        position=2;
    else if (!api(call.name,{"regex","regexp","regex::new","generatedregex","pattern.compile",
                             "re.compile","re.search","re.match","re.fullmatch","re.findall",
                             "re.sub","re.subn","re.split","re.finditer","regexp.compile","regexp.mustcompile"}))
        return RegexRole::unrelated;
    if (call.argument && call.argument!=position) return RegexRole::data;
    return RegexRole::pattern;
}

// Only SQL receivers authorize stripping SQL trivia. Keep the raw text for
// parsing, since folding newlines would hide the end of a line comment.
View sql_body(View text) {
    for (;;) {
        auto first=text.find_first_not_of(spaces);
        if (first==View::npos) return {};
        text.remove_prefix(first);
        if (text.starts_with("--")) {
            auto end=text.find_first_of("\r\n");
            if (end==View::npos) return {};
            text.remove_prefix(end);
        } else if (text.starts_with("/*")) {
            auto end=text.find("*/",2);
            if (end==View::npos) return {};
            text.remove_prefix(end+2);
        } else return text;
    }
}

// SQL verbs occur in normal prose. Reject a sentence
// shaped like "select a value from the list" on both sides of FROM.
bool sql(View s,bool hinted) {
    if (hinted) {
        auto stmt=s;
        if (stmt.ends_with(';')) stmt.remove_suffix(1);
        if (stmt=="begin" || stmt=="commit" || stmt=="rollback" || stmt=="vacuum" ||
            stmt=="begin transaction" || stmt=="begin immediate" || stmt=="begin deferred" ||
            stmt=="begin exclusive") return true;
        if (starts(s,{"pragma ","attach database ","drop table ","drop view ","drop index ",
                      "create virtual table ","create index ","create unique index "})) return true;
    }
    if (s.starts_with("select ")) {
        auto end=s.find(" from ");
        if (end==View::npos) {
            auto value=s.substr(7);
            if (!hinted || value.empty()) return false;
            return value.find(' ')==View::npos || value.find_first_of("(),'")!=View::npos ||
                   contains(value,{" as "," union select "});
        }
        if (end<=7) return false;
        auto columns=s.substr(7,end-7);
        auto source=s.substr(end+6);
        if (source.empty()) return false;
        if (columns.find(' ')!=View::npos && columns.find_first_of("*,()\"'")==View::npos &&
            !contains(columns,{" as ","distinct ","top "})) return false;
        if (hinted) return true;
        auto tail=source.find(' ');
        return tail==View::npos || starts(source.substr(tail),{" where "," as "," join "," left ",
            " right "," inner "," full "," cross "," order by "," group by "," limit "," offset ",
            " union "," having "}) || contains(source,{" where "," join "," on "," order by "," group by "});
    }
    if (s.starts_with("with ")) return contains(s,{" as ("," as("}) && contains(s,{"select "});
    if (starts(s,{"insert into ","replace into ","insert or replace into ","insert or ignore into ",
                  "insert or fail into ","insert or rollback into ","insert or abort into "}))
        return contains(s,{" values "," values("," select "});
    if (s.starts_with("update ")) return contains(s,{" set "}) && s.find('=')!=View::npos;
    if (s.starts_with("delete from ")) return hinted || contains(s,{" where "}) || s.ends_with(';');
    return starts(s,{"create table ","create view ","alter table "}) &&
           contains(s,{"("," as select "," add "," drop "});
}

// A bare selection is also valid host syntax, so require a GraphQL API
// or an operation keyword in addition to a nonempty selection set.
bool graphql(View s,bool hinted) {
    auto open=s.find('{');
    if (open==View::npos || !s.ends_with('}') || open+2>=s.size()) return false;
    if (open==0) return hinted && !starts(s,{"{\"","{ \""});
    return starts(s,{"query ","mutation ","subscription ","fragment ","query{","mutation{","subscription{"});
}

// Positional @0, @1, ... parameters distinguish a Dynamic LINQ predicate
// from many other languages with the same comparison operators.
bool dynamic_linq(View s,View context) {
    bool comparison=contains(s,{"==","!=","<",">"," = ",".contains(",".startswith(",".endswith("});
    if (comparison && api(context,{"where","any","first","parselambda","dynamic-linq"}))
        return true;
    if (!comparison || !word(s.front())) return false;
    auto pos=s.find('@');
    return pos!=View::npos && pos+1<s.size() && s[pos+1]>='0' && s[pos+1]<='9';
}

// A double colon also occurs in Go line directives and C++ names.
// Require a complete XPath axis followed by a plausible node test.
bool xpath_axis(View s) {
    for (auto pos=s.find("::");pos!=View::npos;pos=s.find("::",pos+2)) {
        // The longest axis is descendant-or-self. Bound the backward scan.
        auto end=pos;
        if (end && s[end-1]==' ') --end;
        auto begin=end;
        while (begin && end-begin<18) {
            char c=s[begin-1];
            if ((c<'a' || c>'z') && c!='-') break;
            --begin;
        }
        if (!begin || View("/([ |").find(s[begin-1])==View::npos) continue;
        auto axis=s.substr(begin,end-begin);
        auto test=s.substr(pos+2);
        if (test.starts_with(' ')) test.remove_prefix(1);
        if (test.empty()) continue;
        char c=test.front();
        if (c!='*' && (!word(c) || (c>='0' && c<='9'))) continue;
        for (View name:{"ancestor","ancestor-or-self","attribute","child","descendant",
                        "descendant-or-self","following","following-sibling","namespace",
                        "parent","preceding","preceding-sibling","self"})
            if (axis==name) return true;
    }
    return false;
}

// Without a consumer API, accept only path forms with dialect markers.
// Plain dotted identifiers and double-slash network paths are ambiguous.
Detection paths(View s,View context) {
    if (s.starts_with("xquery version ") ||
        (starts(s,{"for $","let $"}) && contains(s,{" return "})))
        return {"xquery",95,"xquery_flwor_or_prolog"};
    if (api(context,{"xquery","xquerycompiler.compile","compilequery"}) && s.find_first_of("/$({<")!=View::npos)
        return {"xquery",85,"xquery_api"};
    if (api(context,{"xpath","xpath.compile","xpathevaluate","xpathselectelement","xpathselectelements",
                     "selectnodes","selectsinglenode","xpathexpression.compile"}) && s.find_first_of("/@[$(:*")!=View::npos)
        return {"xpath",85,"xpath_api"};
    if (starts(s,{"/","./","(//"}) && (contains(s,{"[@","/@","text()","node()","[contains("}) || xpath_axis(s)))
        return {"xpath",90,"xpath_step"};
    // Both JSONata and JSONPath can start at a $. root.
    if (api(context,{"jsonata","jsonata.compile","jsonata.evaluate"}) && s.find_first_of(".$[(")!=View::npos)
        return {"jsonata",85,"jsonata_api"};
    if (s.size()>2 && ((s.starts_with("$.") && (word(s[2]) || s[2]=='.' || s[2]=='*')) ||
                       (s.starts_with("$[") && s.find(']')!=View::npos)))
        return {"jsonpath",95,"jsonpath_root"};
    if (api(context,{"selecttoken","selecttokens","jpath","jsonpath","jsonpath.parse","jsonpath.read",
                     "json_path","jsonpath_ng.parse","jsonb_path_query"}) && s.find_first_of(".[$")!=View::npos)
        return {"jsonpath",85,"jsonpath_api"};
    if (starts(s,{"$sum(","$map(","$filter(","$reduce(","$count(","$average(","$lookup(","$join(","$sort("})
        && s.ends_with(')')) return {"jsonata",90,"jsonata_function"};
    if (api(context,{"jmespath","jmespath.compile","jmespath.search","jmespath.evaluate"}) &&
        s.find_first_of(".[(")!=View::npos) return {"jmespath",85,"jmespath_api"};
    auto filter=s.find("[?");
    if (filter==View::npos || s.find(' ')<filter || s.find_first_of("/:\\")<filter) return unknown;
    auto close=s.find(']',filter+2);
    if (close!=View::npos && close>filter+2 && (word(s[filter+2]) || starts(s.substr(filter+2),{"!","@","("})))
        return {"jmespath",85,"jmespath_filter"};
    return unknown;
}

// A filter name ends at a delimiter, so "uppercase" is not Jinja's "upper".
bool has_filter(View text,Choices choices) {
    for (size_t pos=text.find('|');pos!=View::npos;pos=text.find('|',pos+1)) {
        auto name=text.substr(pos+1);
        if (name.starts_with(' ')) name.remove_prefix(1);
        for (auto choice:choices)
            if (name.starts_with(choice) && (name.size()==choice.size() || !word(name[choice.size()])))
                return true;
    }
    return false;
}

// Liquid and Jinja share output delimiters and common control tags.
// An explicit consumer or dialect-specific tag/filter breaks the tie.
Detection templates(View s,View context) {
    if (!contains(s,{"{{","{%","{#"}) || !contains(s,{"}}","%}","#}"})) return unknown;
    if (api(context,{"liquid","liquid.parse","liquid.template.parse","liquid.render","liquid.parseandrender"}))
        return {"liquid",90,"liquid_api"};
    if (api(context,{"jinja","jinja2","jinja2.template","jinja.template","render_template_string",
                     "env.from_string","environment.from_string"}))
        return {"jinja",90,"jinja_api"};
    bool liquid=contains(s,{"{% assign ","{% capture ","{% unless ","{% liquid ","{% elsif "}) ||
                has_filter(s,{"upcase","downcase","append:"});
    bool jinja=contains(s,{"{% set ","{% macro ","{% block ","{% extends ","{% elif ","{#"}) ||
               has_filter(s,{"upper","lower","tojson"});
    if (jinja==liquid) return unknown;
    if (liquid) return {"liquid",90,"liquid_syntax"};
    return {"jinja",90,"jinja_syntax"};
}

// A matching closing tag avoids accepting comparisons or generic type
// declarations. Require an HTML tag name to distinguish ordinary XML.
bool html(View s,View context) {
    if (!s.starts_with('<') || !s.ends_with('>')) return false;
    if (s.starts_with("<!doctype html>")) return true;
    auto end=s.find_first_of(" />");
    auto tag=s.substr(1,end-1);
    if (tag.empty() || tag.size()>64) return false;
    if (tag=="br" || tag=="hr" || tag=="img" || tag=="input" || tag=="meta" || tag=="link") return true;
    if (!api(context,{"html","innerhtml","outerhtml","parsehtml"})) {
        constexpr View names[]={"html","head","body","title","style","script","div","span","a","p",
            "h1","h2","h3","h4","h5","h6","ul","ol","li","table","tr","th","td","section","article",
            "main","nav","header","footer","button","form","label","strong","b","em","i","code","pre"};
        bool standard=false;
        for (auto name:names) if (tag==name) standard=true;
        if (!standard) return false;
    }
    for (auto close=s.find("</",end);close!=View::npos;close=s.find("</",close+2)) {
        auto name=s.substr(close+2);
        if (name.starts_with(tag) && name.substr(tag.size()).starts_with('>')) return true;
    }
    return false;
}

// Look for a selector followed by a declaration, excluding object literals.
bool css(View s) {
    auto brace=s.find('{');
    if (brace==View::npos || !brace || !s.ends_with('}')) return false;
    if (!word(s.front()) && !starts(s,{".","#",":","*","["})) return false;
    auto body=s.substr(brace+1);
    auto colon=body.find(':');
    if (colon==View::npos || colon+2>=body.size()) return false;
    auto name=body.substr(0,colon);
    if (name.starts_with(' ')) name.remove_prefix(1);
    // A log message with a format specifier also has the form "word {id:00}".
    if (word(s.front()) && body.find(';')==View::npos && name.find('-')==View::npos &&
        name!="color" && name!="background" && name!="display" && name!="width" && name!="height") return false;
    return !name.empty() && name.find_first_not_of("abcdefghijklmnopqrstuvwxyz-0123456789")==View::npos;
}

// A single verb like "echo" has little evidence without shell operators
// or a process API. Named PowerShell cmdlets are more distinctive.
Detection command(View s,View context) {
    if (starts(s,{"#!/bin/sh ","#!/bin/bash ","#!/usr/bin/env bash ","#!/usr/bin/env sh "}))
        return {"shell",95,"shell_shebang"};
    auto cmd=s.substr(0,s.find_first_of(" |;"));
    constexpr View cmdlets[]={"get-process","get-service","get-childitem","get-content","get-item",
                              "get-command","write-host","write-output","set-location","invoke-webrequest",
                              "invoke-restmethod"};
    for (auto name:cmdlets) if (cmd==name) return {"powershell",90,"powershell_cmdlet"};
    if (api(context,{"powershell","pwsh","addscript","invoke-expression"}) && s.find_first_of("$-|")!=View::npos)
        return {"powershell",85,"powershell_api"};
    if (starts(s,{"echo ","printf ","cat ","ls ","grep ","find ","curl ","cd ","git ","sed ","awk ",
                  "export ","mkdir ","rm ","touch ","chmod ","tar ","bash ","sh ","python ","python3 "}) &&
        (contains(s,{" |"," && "," || ","; "," > "," >> ","$(","${"," -"}) ||
         api(context,{"shell","bash","sh","system","popen","exec","runcommand","execsync","subprocess.run"})))
        return {"shell",85,"shell_command"};
    return unknown;
}

// Identify pattern combinations without compiling untrusted expressions.
// A single backslash, wildcard, bracket or anchor is common in file paths.
bool pattern(View s) {
    if (s.starts_with('^') && s.ends_with('$') && s.size()>2) return true;
    if (starts(s,{"(?<","(?p<","(?:","(?=","(?!"}) && s.find(')')!=View::npos) return true;
    if (s.find('/')!=View::npos || contains(s,{":\\","\\\\"})) return false;
    return contains(s,{"\\d+","\\w+","\\s+","\\d{","\\w{","\\s*","\\d*","\\w*",
                       "]+","]{","]*"}) && s.find(' ')==View::npos;
}
}

// Classify evidence only. The host must still validate syntax before it
// publishes any facts. Explicit APIs disambiguate short expressions.
Detection detect(View text,View context) {
    if (text.size()>max_text) return {"unknown",0,"size_limit"};
    if (text.find('\0')!=View::npos) return {"unknown",0,"binary",true};
    if (context.size()>max_context) context.remove_prefix(context.size()-max_context);
    char source[max_text],prefix[max_context];
    auto s=fold(text,source);
    if (s.empty()) return {"unknown",0,"empty"};
    auto before=fold(context,prefix);
    // Some scanners include the C# verbatim or Python raw string marker.
    if (before.ends_with('@') || before.ends_with('r')) {
        auto site=before.substr(0,before.size()-1);
        if (site.ends_with(' ')) site.remove_suffix(1);
        if (site.ends_with('(') || site.ends_with(',')) before=site;
    }
    auto site=call_site(before);
    auto call=site.name;
    if (api(call,{"log","debug","info","warn","warning","trace","error","logdebug","loginformation",
                  "logwarning","logerror","logtrace","logcritical","print","println","writeline","printf"}))
        return {"unknown",0,"log_context",true};
    auto regex=regex_role(site);
    if (regex==RegexRole::data) return {"unknown",0,"data_argument",true};
    if (regex==RegexRole::pattern) return {"regex",90,"regex_api",true};
    // The API name alone is weak evidence beyond the first argument.
    // Python jmespath.search(expression, data) takes data in position two.
    if (site.argument>1) {
        if (api(call,{"jmespath.search","jmespath.evaluate","jsonata.evaluate","liquid.render"}))
            return {"unknown",0,"data_argument",true};
        if (site.argument!=2 || !api(call,{"jsonpath.read","jsonb_path_query"})) call={};
    }
    auto query=paths(s,call);
    if (query.score) return query;
    bool database=api(call,{"sql","dapper","jdbc","query","queryasync","queryfirst","querysingle",
                            "execute","executemany","executescript","executeasync","executequery","executeupdate","preparestatement",
                            "fromsql","fromsqlraw","sqlquery","sqlqueryraw","executesqlraw","commandtext"});
    if (database && starts(s,{"--","/*"})) {
        auto body=fold(sql_body(text),source);
        if (sql(body,true)) return {"sql",95,"sql_api"};
        return unknown;
    }
    if (sql(s,database)) return {"sql",database?95u:85u,database?"sql_api":"sql_statement"};
    if (graphql(s,api(call,{"gql","graphql","graphql.parse","graphql.query","graphql.execute"})))
        return {"graphql",90,"graphql_selection"};
    if (dynamic_linq(s,call)) return {"dynamic-linq",85,"linq_predicate"};
    auto dialect=templates(s,call);
    if (dialect.score) return dialect;
    if (html(s,call)) return {"html",90,"html_tag"};
    if (css(s)) return {"css",85,"css_rule"};
    auto script=command(s,call);
    if (script.score) return script;
    if (pattern(s)) return {"regex",85,"regex_pattern"};
    return unknown;
}
}
