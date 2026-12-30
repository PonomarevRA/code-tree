#pragma once
#include "business_sql_scope.hpp"

namespace ct::business {
class Sql {
    const Tokens& ts;
    Output& out;
    SqlTables tables;
    Names exported;
    bool standalone=false;

    // Independent scripts can create the same table in different databases.
    // Only standalone DML after an unconditional CREATE can use this evidence.
    // Routines, views and other files still require an unambiguous catalog key.
    void relation(Id caller,size_t position,const SqlName& name,bool write) {
        if (standalone && tables.expired(name.key,position)) return;
        String prefix=write ? "writes:" : "reads:";
        auto local=tables.local.find(name.key);
        if (standalone && local!=tables.local.end() && local->second.id!=UINT32_MAX &&
            ts.same_session(local->second.position,position)) {
            String key=prefix+"sql-local:"+out.path()+":"+std::to_string(local->second.id);
            if (exported.insert(key).second) out.declare(local->second.id,key);
            out.site(caller,ts[position],name.label,key);
        } else {
            out.site(caller,ts[position],name.label,prefix+"sql:"+name.key);
        }
    }

    // Semicolons inside a balanced procedural body do not end CREATE.
    size_t boundary(size_t i,bool routine) const {
        size_t depth=0;
        for (;i<ts.size();i=ts.next(i)) {
            View k=ts.at(i);
            if (!depth && k==";") return i;
            if (!routine) continue;
            if (k=="begin" || k=="case") ++depth;
            if (k=="end" && depth) {
                // END IF and END LOOP close a control statement, not BEGIN.
                auto tail=ts.at(i+1);
                if (tail=="if" || tail=="loop" || tail=="while" || tail=="repeat") ++i;
                else {
                    --depth;
                    if (tail=="case") ++i;
                }
            }
        }
        return i;
    }

    // Retain a CTE only in its own statement or parenthesized subquery.
    // Visibility starts at WITH, so inner names cannot hide earlier outer reads.
    void aliases(size_t i,size_t end,Names& found) const {
        size_t j=i+1+(ts.at(i+1)=="recursive");
        while (j<end && ts.word(j)) {
            size_t after=ts.at(j+1)=="(" ? ts.next(j+1) : j+1;
            if (ts.at(after)!="as") break;
            ++after;
            if (ts.at(after)=="not" && ts.at(after+1)=="materialized") after+=2;
            else if (ts.at(after)=="materialized") ++after;
            if (ts.at(after)!="(") break;
            found.insert(ts[j].key);
            j=ts.next(after);
            if (ts.at(j)!=",") break;
            ++j;
        }
    }

    // Each nested query tracks its own comma list and USING clause.
    // A comma in a function call cannot start a table dependency.
    struct QueryScope {
        Names aliases;
        bool sources=false,awaiting_using=false;

        bool read(const Token& t,View previous) {
            static const Names stop{"where","group","having","order","limit","offset","fetch",
                "returning","union","except","intersect","window","set","select","for"};
            if (stop.contains(t.key)) sources=awaiting_using=false;
            if ((t.key=="into" && previous=="merge") || (t.key=="from" && previous=="delete"))
                awaiting_using=true;
            if (t.key=="using" && awaiting_using) {
                awaiting_using=false;
                sources=true;
                return true;
            }
            if (t.key=="from" && previous!="delete") sources=true;
            return t.key=="from" || t.key=="join" || (sources && t.key==",");
        }
    };

    // A local CTE wins over an unqualified catalog table.
    static bool hidden(const std::vector<QueryScope>& scopes,const String& key) {
        for (auto it=scopes.rbegin();it!=scopes.rend();++it)
            if (it->aliases.contains(key)) return true;
        return false;
    }

    // TRUNCATE accepts a list of relations. Consume only its targets so
    // modifiers and commas elsewhere in the statement cannot become writes.
    size_t truncate_targets(Id caller,size_t start,size_t end) {
        if (ts.at(start)=="table") ++start;
        while (start<end) {
            bool only=ts.at(start)=="only";
            if (only) ++start;
            bool wrapped=only && ts.at(start)=="(";
            if (wrapped) ++start;
            if (!ts.word(start)) break;
            auto name=sql_name(ts,start);
            if (wrapped && ts.at(name.end)!=")") break;
            relation(caller,start,name,true);
            start=name.end;
            if (wrapped || (!only && ts.at(start)=="*")) ++start;
            if (ts.at(start)!=",") break;
            ++start;
        }
        return start;
    }

    // Separate data dependencies from CALL/EXEC and expression functions.
    // Explicit procedure calls use a different key from same-named functions.
    void references(Id caller,size_t begin,size_t end) {
        static const Names syntax{"select","from","join","in","as","on","where","values","exists",
            "with","case","group","order","by","and","or","not","if","return","then","else",
            "when","over","partition","filter","cast","into","insert","update","delete","set",
            "union","all","distinct","except","intersect","table","using","primary","key"};
        std::vector<QueryScope> scopes(1);
        for (size_t i=begin;i<end;++i) {
            auto k=ts.at(i);
            if (k=="(") {
                if (scopes.size()>=256) throw Invalid{};
                scopes.emplace_back();
            } else if (k==")" && scopes.size()>1) scopes.pop_back();
            if (k==";") scopes.back()={};
            if (!ts.word(i) && k!=",") continue;
            if (k=="with") aliases(i,end,scopes.back().aliases);

            if (k=="truncate" && (i==begin || ts.at(i-1)==";" || ts.at(i-1)=="begin" ||
                                  ts.at(i-1)=="then" || ts.at(i-1)=="else")) {
                i=truncate_targets(caller,i+1,end)-1;
                continue;
            }
            bool write=(k=="update" && ts.at(i-1)!="then" && ts.at(i-1)!="for") || (k=="into" && (ts.at(i-1)=="insert" || ts.at(i-1)=="merge")) ||
                (k=="from" && ts.at(i-1)=="delete");
            bool read=scopes.back().read(ts[i],ts.at(i-1)) && !write;
            if (k=="," && !read) continue;
            bool call=k=="call" || k=="exec" || k=="execute";
            if (write || read || call) {
                size_t start=i+1;
                // ONLY (schema.table) is still a relation. Ignore the
                // LATERAL modifier without swallowing a following subquery.
                bool only=!call && ts.at(start)=="only";
                if (only || (read && ts.at(start)=="lateral")) ++start;
                bool wrapped=only && ts.at(start)=="(";
                if (wrapped) ++start;
                if (!ts.word(start)) continue;
                auto name=sql_name(ts,start);
                if (wrapped && ts.at(name.end)!=")") continue;
                i=wrapped ? name.end : name.end-1;
                if (read && ts.at(name.end)=="(") {
                    out.site(caller,ts[start],name.label,"sql:function:"+name.key,ts.arity(name.end));
                } else if (call) {
                    if (k=="call") {
                        Id n=ts.at(name.end)=="(" ? ts.arity(name.end) : 0;
                        out.site(caller,ts[start],name.label,"sql:procedure:"+name.key,n);
                    } else if (name.key!="immediate") {
                        out.site(caller,ts[start],name.label,"sql:exec:"+name.key);
                    }
                } else if (!hidden(scopes,name.key)) {
                    relation(caller,start,name,write);
                }
                continue;
            }
            if (syntax.contains(ts[i].key) || ts.at(i-1)==".") continue;
            auto name=sql_name(ts,i);
            if (ts.at(name.end)=="(")
                out.site(caller,ts[i],name.label,"sql:function:"+name.key,ts.arity(name.end));
            i=name.end-1;
        }
    }

    // Emit plain unquoted DDL only. Dynamic SQL and quoted procedure bodies
    // remain opaque. Views can read other views or tables in later files.
    size_t create(size_t i) {
        if (ts.at(i)=="or" && (ts.at(i+1)=="replace" || ts.at(i+1)=="alter")) i+=2;
        if ((ts.at(i)=="local" || ts.at(i)=="global") &&
            (ts.at(i+1)=="temp" || ts.at(i+1)=="temporary")) ++i;
        if (ts.at(i)=="unlogged" && ts.at(i+1)=="table") ++i;
        bool temporary=ts.at(i)=="temp" || ts.at(i)=="temporary";
        if (temporary || ts.at(i)=="materialized") ++i;
        auto kind=ts.at(i++);
        if (kind=="proc") kind="procedure";
        bool routine=kind=="procedure" || kind=="function";
        if (!routine && kind!="view" && kind!="table") return boundary(i,false);
        bool conditional=ts.at(i)=="if" && ts.at(i+1)=="not" && ts.at(i+2)=="exists";
        if (conditional) i+=3;
        if (!ts.word(i)) return boundary(i,routine);
        auto name=sql_name(ts,i);
        Id id=out.node(ts[i],name.label,kind);
        size_t begin=name.end;
        bool parameters=ts.at(begin)=="(";
        if (routine) {
            Id high=parameters ? ts.arity(begin) : 0;
            out.declare(id,"sql:"+String(kind)+":"+name.key,high,high);
            if (kind=="procedure") out.declare(id,"sql:exec:"+name.key);
        } else {
            out.declare(id,"reads:sql:"+name.key);
            out.declare(id,"writes:sql:"+name.key);
        }
        if (parameters) begin=ts.next(begin);
        size_t end=boundary(begin,routine);
        if (kind=="table" || kind=="view") {
            while (begin<end && ts.at(begin)!="as") begin=ts.next(begin);
        } else {
            while (begin<end && ts.at(begin)!="as" && ts.at(begin)!="begin" &&
                   ts.at(begin)!="return" && ts.at(begin)!="is") begin=ts.next(begin);
        }
        if (begin<end) references(id,begin,end);
        if (kind=="table") tables.define(name,i,id,end,temporary,conditional);
        return end;
    }
public:
    Sql(const Tokens& input,Output& result):ts(input),out(result),tables(input) {}

    // Standalone DML receives a physical query node instead of a fictitious routine.
    void run() {
        static const Names statements{"select","with","insert","update","delete","merge",
                                       "truncate","call","exec","execute"};
        for (size_t i=0;i<ts.size();) {
            tables.advance(i);
            if (ts.at(i)=="create") i=create(i+1)+1;
            else {
                size_t end=boundary(i,false);
                if (statements.contains(ts[i].key)) {
                    // Keep existing SQL occurrence numbers stable as psql
                    // exposes additional queries. Never include connection data.
                    String signature;
                    if (ts.follows_client(i)) signature="psql "+ts[i].key;
                    Id id=out.node(ts[i],ts[i].raw,"query",signature);
                    standalone=true;
                    references(id,i,end);
                    standalone=false;
                }
                i=end+1;
            }
        }
    }
};

// GraphQL fragment spreads are dependencies, not calls. Names are case-sensitive.
// Skip schema definitions, inline fragments, comments and string arguments.
inline void graphql(const Tokens& ts,Output& out) {
    for (size_t i=0;i<ts.size();) {
        auto k=ts.at(i);
        if (k=="type" || k=="interface" || k=="input" || k=="enum" || k=="schema") {
            // SDL braces describe types. They are not anonymous operations.
            size_t open=ts.until(i+1,"{");
            i=open==ts.size() ? open : ts.next(open);
            continue;
        }
        if (k!="fragment" && k!="query" && k!="mutation" && k!="subscription" && k!="{") {
            i=ts.next(i);
            continue;
        }
        size_t open=ts.until(i,"{");
        if (open==ts.size()) throw Invalid{};
        size_t name=ts.word(i+1) && i!=open ? i+1 : i;
        bool fragment=k=="fragment";
        if (fragment && (name==i || ts.at(i+2)!="on")) throw Invalid{};
        Id id=out.node(ts[name],i==open ? "query" : ts[name].raw,fragment ? "fragment" : "operation");
        if (fragment) out.declare(id,"uses:graphql:"+ts[name].key);
        for (size_t j=open+1;j<ts[open].close;++j) {
            if (ts.at(j)=="..." && ts.word(j+1) && ts.at(j+1)!="on") {
                auto& target=ts[j+1];
                out.site(id,target,target.raw,"uses:graphql:"+target.key);
            }
        }
        i=ts.next(open);
    }
}
}
