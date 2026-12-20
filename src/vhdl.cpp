#include "hdl.hpp"

namespace ct::hdl {
// The entity can be declared after the architecture or in a separate file.
void Unit::implements(size_t entity) {
    entity_scope="vhdl:"+String(t[entity]);
    out.use(owner,t.at(entity),t.spelling(entity),"implements:hdl:"+entity_scope);
}

namespace {
// A group may contain several identifiers before a single mode and type.
// Ignore parentheses in type constraints, aggregates and default expressions.
void names(const Tokens& t,Unit& unit,size_t start,size_t end,bool ports) {
    if (t[start]=="signal") ++start;
    auto i=start;
    while (i<end && t.name(i) && t[i+1]==",") i+=2;
    if (i>=end || !t.name(i) || t[i+1]!=":") return;
    for (size_t j=start;j<=i;j+=2) {
        if (ports) unit.port(j);
        else unit.member(j,"hdl-signal");
    }
}

// Avoid consuming ports from component declarations nested in an architecture.
void ports(const Tokens& t,Unit& unit,size_t open) {
    size_t start=open+1,end=t.next(open)-1;
    for (size_t i=start;i<end;i=t.next(i)) {
        if (t[i]!=";") continue;
        names(t,unit,start,i,true);
        start=i+1;
    }
    names(t,unit,start,end,true);
}

// Accept direct local entity instantiation and default component binding.
// A foreign library is never silently redirected to an entity in work.
size_t instance(const Tokens& t,Unit& unit,size_t label) {
    size_t target=label+2;
    bool direct=t[target]=="entity";
    if (direct || t[target]=="component") ++target;
    if (t.name(target) && t[target+1]==".") target+=2;
    if (!t.name(target)) return label;
    size_t cursor=target+1;
    if (direct && t[cursor]=="(") cursor=t.next(cursor);
    bool generics=t[cursor]=="generic" && t[cursor+1]=="map" && t[cursor+2]=="(";
    if (generics) cursor=t.next(cursor+2);
    size_t open=cursor;
    if (t[cursor]=="port" && t[cursor+1]=="map" && t[cursor+2]=="(") {
        open=cursor+2;
        cursor=t.next(open);
    } else if (!direct && !generics) return label;
    if (t[cursor]!=";") return label;
    unit.instance(label,target,open,"vhdl");
    return cursor;
}

// VHDL allows a bare end, the design unit kind, its name, or both.
// Named process, generate and component endings stay within the architecture.
bool closing(const Tokens& t,size_t i,View kind,View name) {
    if (t[i]!="end") return false;
    ++i;
    if (t[i]==kind) ++i;
    if (t[i]==name) ++i;
    return t[i]==";";
}

// Port clauses follow any generics in an entity's header.
size_t entity(const Tokens& t,Output& out,size_t name) {
    Unit unit(t,out,name,"hdl-entity","vhdl:"+String(t[name]));
    size_t i=name+2;
    if (t[i]=="generic" && t[i+1]=="(") {
        i=t.next(i+1);
        if (t[i]==";") ++i;
    }
    if (t[i]=="port" && t[i+1]=="(") {
        ports(t,unit,i+1);
        i=t.next(i+1);
    }
    for (;i<t.size();i=t.next(i))
        if (closing(t,i,"entity",t[name])) return i;
    throw Invalid{};
}

// Only architecture-level declarations and explicitly labelled instances
// contribute facts. Type references, process labels and call labels do not.
size_t architecture(const Tokens& t,Output& out,size_t name) {
    size_t design=name+2;
    Unit unit(t,out,name,"hdl-architecture","vhdl:"+String(t[design])+"."+String(t[name]));
    unit.implements(design);
    bool body=false;
    for (size_t i=name+4;i<t.size();i=t.next(i)) {
        if (closing(t,i,"architecture",t[name])) return i;
        if (t[i]=="begin") body=true;
        if (!body && t[i]=="signal") {
            auto start=i+1;
            while (i<t.size() && t[i]!=";") i=t.next(i);
            if (i==t.size()) throw Invalid{};
            names(t,unit,start,i,false);
        }
        if (body && (t[i-1]=="begin" || t[i-1]==";" || t[i-1]=="then" || t[i-1]=="else"))
            unit.assignment(i);
        if (body && t.name(i) && t[i+1]==":") i=instance(t,unit,i);
    }
    throw Invalid{};
}
}

// Require the complete opening phrase. An entity reference in a configuration
// or a direct instantiation cannot introduce another entity definition.
void vhdl(const Tokens& t,Output& out) {
    for (size_t i=0;i<t.size();++i) {
        if (t[i]=="entity" && t.name(i+1) && t[i+2]=="is")
            i=entity(t,out,i+1);
        else if (t[i]=="architecture" && t.name(i+1) && t[i+2]=="of" &&
                 t.name(i+3) && t[i+4]=="is")
            i=architecture(t,out,i+1);
    }
}
}
