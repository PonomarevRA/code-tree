#include "trace/facts.hpp"
#include <iostream>
#include <stdexcept>

namespace {
using namespace ct::trace;
using ct::Id;

// Release builds disable assert. Report the failing fixture line instead.
void verify(bool ok,int line) {
    if (!ok) throw std::runtime_error("local flow check at line "+std::to_string(line));
}
#define CHECK(...) verify((__VA_ARGS__),__LINE__)

// Use a temporary source buffer to test ownership of names and positions.
Method parse(std::string body) {
    auto facts=extract_cs({"Flow.cs","class C { "+body+" }"},{});
    CHECK(facts.methods.size()==1);
    return std::move(facts.methods.front());
}

// Return a unique predecessor and check the relationship direction.
Id source(const Method& method,Id to,const std::string& relation) {
    Id result=none;
    for (auto& edge:method.links) {
        if (edge.to!=to || edge.relation!=relation) continue;
        CHECK(result==none);
        result=edge.from;
    }
    CHECK(result<method.values.size());
    return result;
}

const Value& argument(const Method& method,size_t call,size_t arg=0) {
    return method.values.at(method.calls.at(call).args.at(arg).value);
}

// Named and positional argument references must keep source order even
// when a nested result feeds a parameter with another name.
void paths() {
    auto m=parse(R"(int? Map(int? num, int other = 7) {
    var copy = num;
    if (copy == null) return null;
    return Sink(other, input: Wrap(copy));
})");
    CHECK(!m.incomplete && m.parameters.size()==2 && m.calls.size()==2 && m.returns.size()==2);
    CHECK(m.pos==Pos{1,16} && m.calls[0].pos==Pos{4,31} && m.calls[1].pos==Pos{4,12});
    CHECK(m.values[m.parameters[0]].name=="num" && m.values[m.parameters[1]].name=="other");
    CHECK(argument(m,0).name=="copy" && argument(m,0).state==State::guarded);
    CHECK(argument(m,0).guard==Pos{3,9});
    Id guard=source(m,m.calls[0].args[0].value,"read");
    CHECK(m.values[guard].kind==Kind::check);
    Id copy=source(m,guard,"check");
    CHECK(m.values[copy].kind==Kind::assignment);
    CHECK(source(m,source(m,copy,"assign"),"read")==m.parameters[0]);
    bool checked=false;
    for (auto& edge:m.links) if (edge.relation=="check") {
        auto& value=m.values[edge.to];
        CHECK(edge.from==copy && value.kind==Kind::check && value.state==State::inherit);
        CHECK(value.guard==Pos{} && value.pos==Pos{3,9});
        checked=true;
    }
    CHECK(checked && argument(m,1).name=="other");
    CHECK(m.calls[1].args[1].name=="input" && m.calls[1].args[1].value==m.calls[0].result);
    CHECK(m.values[source(m,m.returns[0],"return")].state==State::null_value);
    CHECK(source(m,m.returns[1],"return")==m.calls[1].result);

    auto expression=parse("static T Map<T>(this T value) => value;");
    CHECK(expression.extension && expression.returns.size()==1);
    CHECK(source(expression,source(expression,expression.returns[0],"return"),"read")==expression.parameters[0]);
}

// Guards describe the path to each read, never the whole method.
void guards() {
    auto m=parse(R"(void F(object x) {
    if (x != null) Sink(x);
    Sink(x);
    if (x is not null) { Sink(x); }
    if (null == x) { throw new ArgumentNullException(nameof(x)); }
    Sink(x);
    x = null;
    Sink(x);
})");
    CHECK(!m.incomplete && m.calls.size()==6);
    CHECK(argument(m,0).state==State::guarded && argument(m,0).guard==Pos{2,9});
    CHECK(argument(m,1).state==State::inherit && argument(m,1).guard==Pos{});
    CHECK(argument(m,2).state==State::guarded && argument(m,4).state==State::guarded);
    CHECK(argument(m,3).state==State::unknown);
    CHECK(argument(m,5).guard==Pos{} && argument(m,5).state!=State::guarded);
    auto write=source(m,m.calls[5].args.front().value,"read");
    CHECK(m.values[source(m,write,"assign")].state==State::null_value);

    auto helper=parse(R"(void F(object x) {
    ThrowIfNull(x); Sink(x);
    Logger.ThrowIfNull(x); Sink(x);
    ArgumentNullException.ThrowIfNull(x); Sink(x);
    Mutate(ref x); Sink(x);
})");
    CHECK(argument(helper,1).state!=State::guarded && argument(helper,3).state!=State::guarded);
    CHECK(argument(helper,4).kind==Kind::check && argument(helper,5).state==State::guarded);
    CHECK(source(helper,helper.calls[5].args[0].value,"read")==helper.calls[4].args[0].value);
    CHECK(helper.calls[6].args[0].byReference && helper.incomplete);
    CHECK(argument(helper,7).state==State::unknown && argument(helper,7).guard==Pos{});
    auto shadow=parse("void F(object ArgumentNullException, object x) { ArgumentNullException.ThrowIfNull(x); Sink(x); }");
    CHECK(argument(shadow,1).state!=State::guarded);
    auto qualified=parse("void F(object x) { System.ArgumentNullException.ThrowIfNull(x); Sink(x); }");
    CHECK(argument(qualified,1).state==State::guarded);
    auto output=parse("void F(object x) { if(x==null)return; Mutate(out x); Sink(x); }");
    CHECK(output.incomplete && argument(output,1).state==State::unknown);
    auto escaped=parse("void F(object @number) { Sink(@number); }");
    CHECK(argument(escaped,0).name=="number" && argument(escaped,0).width==7);
}

// Sibling blocks reuse the spelling without sharing a version or a guard.
void scopes() {
    auto m=parse(R"(void F(bool flag) {
    { int? num = null; if (num is null) return; Sink(num); }
    { int? num = 2; Sink(num); }
    object other;
    if (flag) other = 7; else other = null;
    Sink(other);
})");
    CHECK(m.calls.size()==3 && m.incomplete);
    CHECK(argument(m,0).state==State::guarded && argument(m,1).state!=State::guarded);
    auto first=source(m,source(m,m.calls[0].args[0].value,"read"),"check");
    CHECK(first!=source(m,m.calls[1].args[0].value,"read"));
    CHECK(argument(m,2).state==State::unknown);
    auto join=source(m,m.calls[2].args[0].value,"read");
    int count=0;
    for (auto& link:m.links) if (link.to==join && link.relation=="merge") ++count;
    CHECK(count==2);
    auto guarded=parse("void F(object x, bool flag) { if(x==null) return; if(flag) x=null; Sink(x); }");
    CHECK(guarded.incomplete && argument(guarded,0).state==State::unknown);
}

// Literal spelling, directives, comments and nested declarations must not
// introduce spurious origins. Coordinates follow one-based UTF-16 columns.
void boundaries() {
    auto facts=extract_cs({"Data.cs",R"(class C {
#if ON
void F(string арг) {
    /*🌙*/ Sink(арг, "do not retain", 8675309, null, true);
    void Local(string арг) { Sink(арг); }
}
#else
void Other() {}
#endif
})"},{"ON"});
    CHECK(facts.methods.size()==2);
    auto& m=facts.methods[0];
    CHECK(m.calls.size()==1 && facts.methods[1].calls.size()==1);
    CHECK(m.calls[0].pos==Pos{4,12} && argument(m,0).width==3);
    CHECK(argument(m,0,1).name=="literal" && argument(m,0,2).name=="literal");
    CHECK(argument(m,0,3).state==State::null_value && argument(m,0,4).state==State::nonnull);
    auto risky=parse("void F(object x) { if(x!=null && Check(x)) Sink(x); }");
    CHECK(risky.incomplete && argument(risky,0).state!=State::guarded);
    auto loop=parse("void F(object x) { if (x==null) return; while(Test()) x=null; Sink(x); }");
    CHECK(loop.incomplete && loop.calls.empty());
}

// Only gaps that reach an occurrence may weaken a backward answer.
// Forward and return-set queries still see the cumulative method flag.
void prefixes() {
    auto tail=parse(R"(object F(object x) {
    if ((x) == (null)) return null;
    Sink(x);
    while (More()) x=null;
    return x;
})");
    CHECK(tail.incomplete && tail.returns.size()==1);
    CHECK(!tail.values.at(tail.parameters.front()).incomplete);
    CHECK(!tail.values.at(tail.returns.front()).incomplete);
    CHECK(!argument(tail,0).incomplete && argument(tail,0).state==State::guarded);
    auto check=source(tail,tail.calls[0].args[0].value,"read");
    CHECK(!tail.values[check].incomplete && tail.values[check].kind==Kind::check);

    auto early=parse(R"(void F(object x) {
    if (!(x is not null)) { Log(x ?? "missing"); return; }
    Sink(x);
})");
    CHECK(early.incomplete && argument(early,0).incomplete);
    CHECK(!argument(early,1).incomplete && argument(early,1).state==State::guarded);
    auto arms=parse(R"(void F(object x, bool flag) {
    if (flag) Log(x ?? "missing"); else Sink(x);
    Sink(x);
})");
    CHECK(arms.incomplete && !argument(arms,1).incomplete && argument(arms,2).incomplete);
    auto missing=parse("void F(object x) { if (field==null) return; Sink(x); }");
    CHECK(missing.incomplete && missing.values.at(1).incomplete);
    CHECK(missing.values.at(1).state==State::unknown && !argument(missing,0).incomplete);
    auto rewritten=parse("void F(object x) { Mutate(ref x); if(x==null) return; Sink(x); }");
    CHECK(rewritten.incomplete && argument(rewritten,1).incomplete);
    auto ordinary=parse("void F(object x) { using var d=Open(); if (!(x==null)) Sink(x); }");
    CHECK(!ordinary.incomplete && argument(ordinary,1).state==State::guarded);
    auto prior=parse("void F(int n, object x) { n += 2; if(x == null) return; Sink(x); }");
    CHECK(prior.incomplete && argument(prior,0).incomplete);
}

// An opaque write must cut the reaching definition and its guard, even
// when the local function that performs it appears after the final read.
void hidden_writes() {
    for (std::string body:{
            R"(var s = $"{x = null}";)",
            R"(var s = $@"{x = null}";)",
            R"(var s = @$"{x = null}";)",
            R"(Log("ok" + $"{x = null}");)",
            R"(if (flag) { Log($"{x = null}"); })",
            "Get(x = null).Value = null;",
            "Get(ref x).Value = null;",
            "Clear();"}) {
        auto facts=extract_cs({"Writes.cs",
            "class C { static void Test(string x, bool flag) { if(x is null) return; "+body+
            " System.Console.WriteLine(x); void Clear() { x = null; } } }"},{});
        CHECK(facts.methods.size()==2);
        auto& test=facts.methods.front();
        CHECK(test.incomplete && !test.calls.empty());
        auto& last=test.calls.back();
        CHECK(test.values.at(last.result).name=="WriteLine");
        auto& use=test.values.at(last.args.at(0).value);
        CHECK(use.name=="x" && use.state==State::unknown && use.guard==Pos{} && use.incomplete);
        for (auto& edge:test.links)
            if (edge.to==last.args[0].value) CHECK(test.values.at(edge.from).kind!=Kind::check);
    }

    auto plain=parse(R"(void F(string x) { if(x==null)return; Log("{x = null}"); Sink(x); })");
    CHECK(argument(plain,1).state==State::guarded);
    auto reassigned=parse(R"(void F(string x) { Log($"{x=null}"); x="known"; Sink(x); })");
    auto write=source(reassigned,reassigned.calls.at(1).args.at(0).value,"read");
    CHECK(reassigned.values.at(write).kind==Kind::assignment);
    CHECK(reassigned.values.at(source(reassigned,write,"assign")).state==State::nonnull);
}

// Null and non-null arms both have a check as predecessor, but only the
// non-null arm carries proof. A contextual keyword is not proof either.
void refined_inputs() {
    auto m=parse("void F(string x) { if(x != null) return; Check(x); }");
    CHECK(argument(m,0).state==State::null_value && argument(m,0).guard==Pos{});
    auto check=source(m,m.calls.at(0).args.at(0).value,"read");
    CHECK(m.values.at(check).kind==Kind::check && source(m,check,"check")==m.parameters.at(0));

    auto facts=extract_cs({"Names.cs",R"(class C {
        static string nameof(string z) => null;
        static void Test(string x) { var s = nameof(x); Sink(s); }
    })"},{});
    auto& caller=facts.methods.at(1);
    auto write=source(caller,caller.calls.at(1).args.at(0).value,"read");
    auto result=source(caller,write,"assign");
    CHECK(caller.values.at(result).kind==Kind::result && caller.values.at(result).state!=State::nonnull);
    CHECK(result==caller.calls.at(0).result && argument(caller,0).name=="x");
    auto variadic=parse("void Log(int level, params string[] args) { Sink(args); }");
    CHECK(variadic.variadic && !caller.variadic && variadic.parameters.size()==2);
}

// Binding attributes apply to the annotated parameter only. A nested
// member check refines the exact receiver path on its surviving branch.
void member_inputs() {
    auto m=parse(R"(void F([FromBody] Request request, [A, Mvc.FromQueryAttribute(Name="x")] int x,
                  [FromHeader] int h, [FromRoute] int r, [FromForm] int f, [Other(FromBody)] int y) {
    if ((request.Body.Num) is null) return;
    Sink(request.Body.Num, request.Body.Other);
})");
    CHECK(!m.incomplete && m.parameters.size()==6 && m.normalExits==2);
    for (size_t i=0;i<6;++i) CHECK(m.values[m.parameters[i]].http==(i<5));
    auto& num=argument(m,0);
    CHECK(num.kind==Kind::member_read && num.path=="Body.Num" && num.state==State::guarded);
    CHECK(num.guard==Pos{3,23} && argument(m,0,1).state==State::inherit);
    auto check=source(m,m.calls[0].args[0].value,"read");
    CHECK(m.values[check].kind==Kind::check && m.values[check].path=="Body.Num");
    CHECK(source(m,source(m,check,"member"),"read")==m.parameters[0]);
    CHECK(argument(m,0,1).path=="Body.Other");

    auto helper=parse("void F(Dto a,Dto b) { ArgumentNullException.ThrowIfNull(a.Num); Save(a.Num,b.Num); }");
    CHECK(argument(helper,0).kind==Kind::check && argument(helper,0).path=="Num");
    CHECK(argument(helper,1).state==State::guarded && argument(helper,1,1).state==State::inherit);
    CHECK(helper.exits.empty());
}

// Copies preserve receiver identity until rebinding. Siblings, fresh
// allocations and the replaceable parent of a nested path are distinct.
void member_versions() {
    auto m=parse(R"(void F(Dto a, Dto b, string x) {
        var copy=a;
        copy.Num=x;
        if (null==a.Num) return;
        Sink(copy.Num,b.Num);
        a.Num=null;
        Sink(copy.Num);
        copy=new Dto { Num=x };
        Sink(copy.Num,a.Num);
    })");
    CHECK(!m.incomplete && m.calls.size()==3);
    auto check=source(m,m.calls[0].args[0].value,"read");
    auto write=source(m,check,"check");
    CHECK(m.values[write].kind==Kind::member_write && m.values[write].path=="Num");
    CHECK(source(m,source(m,write,"member-write"),"read")==m.parameters[2]);
    CHECK(argument(m,0).state==State::guarded && argument(m,0,1).state==State::inherit);
    auto replaced=source(m,m.calls[1].args[0].value,"read");
    CHECK(argument(m,1).guard==Pos{} && m.values[source(m,replaced,"member-write")].state==State::null_value);
    CHECK(source(m,m.calls[2].args[0].value,"read")!=replaced);
    CHECK(source(m,m.calls[2].args[1].value,"read")==replaced);
    auto nested=parse(R"(void F(Dto a,string x) {
        a.Body.Num=x;
        a.Body=new Dto { Num=null };
        Sink(a.Body.Num);
    })");
    auto body=source(nested,nested.calls[0].args[0].value,"read");
    CHECK(nested.values[source(nested,body,"member-write")].state==State::null_value);
    auto current=parse("string Num; void F(string x){ this.Num=x; Sink(Num); Num=null; Sink(this.Num); }");
    CHECK(current.calls.size()==2 && !current.incomplete);
    CHECK(argument(current,0).path=="Num" && argument(current,1).path=="Num");
    CHECK(source(current,current.calls[0].args[0].value,"read")!=source(current,current.calls[1].args[0].value,"read"));
}

// A call can mutate an object, including through an alias. A guard saved
// before that call must never prove the null state of the new version.
void member_calls() {
    auto m=parse(R"(void F(Db db, Dto a, string x, bool save) {
        a.Num=x;
        var copy=a;
        if (copy.Num==null) return;
        db.Rows.Add(a);
        Sink(copy.Num);
        if (save) db.SaveChanges();
        Save(copy);
    })");
    CHECK(m.calls.size()==4 && m.incomplete);
    auto& add=m.calls[0];
    CHECK(add.receiver=="db.Rows" && add.receiverVersion==m.parameters[0] && !add.conditional);
    CHECK(m.calls[2].receiver=="db" && m.calls[2].conditional);
    auto state=source(m,add.args[0].value,"member-state");
    CHECK(m.values[state].kind==Kind::member_read && m.values[state].state==State::guarded);
    CHECK(m.values[source(m,state,"read")].kind==Kind::check);
    CHECK(argument(m,1).state==State::unknown && argument(m,1).guard==Pos{});
    CHECK(source(m,m.calls[1].args[0].value,"after-member")==add.args[0].value);
    CHECK(source(m,m.calls[3].args[0].value,"after-call")==add.args[0].value);

    auto returned=parse("Dto F(string x) => new Dto { Num=x };");
    auto obj=source(returned,returned.returns[0],"return");
    auto prop=source(returned,obj,"member-state");
    CHECK(returned.values[prop].path=="Num" && returned.normalExits==1 && returned.exits.empty());
    auto changed=parse("void Set(Dto a,string x) { var alias=a; alias.Num=x; a=new Dto { Num=null }; }");
    CHECK(changed.normalExits==1 && changed.exits.size()==1 && changed.exits[0].parameter==changed.parameters[0]);
    auto rhs=source(changed,changed.exits[0].value,"member-write");
    CHECK(source(changed,rhs,"read")==changed.parameters[1]);
    auto only_rebound=parse("void Set(Dto a,string x) { a=new Dto(); a.Num=x; }");
    CHECK(only_rebound.exits.empty());
    auto arrow=parse("void Set(Dto a,string x) => a.Num=x;");
    CHECK(arrow.exits.size()==1 && arrow.values.at(arrow.exits[0].value).path=="Num");
}

// Await suspends execution before assigning the result. It invalidates a
// pre-existing guard, without discarding the fresh result's projection.
void member_results() {
    auto m=parse(R"(async Task F(Dto a,Dto b) {
        if(b.Num==null) return;
        var row=await Service.MapAsync(a).ConfigureAwait(false);
        if(row.Num==null) return;
        Sink(row.Num,b.Num);
    })");
    CHECK(m.calls.size()==2 && argument(m,1).state==State::guarded);
    auto check=source(m,m.calls[1].args[0].value,"read");
    auto receiver=source(m,check,"member");
    CHECK(m.values[receiver].name=="row" && m.values[check].state==State::inherit);
    CHECK(m.values[receiver].incomplete==m.values[check].incomplete);
    CHECK(argument(m,1,1).state==State::unknown && argument(m,1,1).guard==Pos{});
    auto projected=parse("string F(Dto a) => Map(a).Body.Num;");
    auto output=source(projected,projected.returns.at(0),"return");
    CHECK(projected.values[output].path=="Body.Num");
    CHECK(source(projected,output,"member")==projected.calls.at(0).result);
}

// A copied child and its parent path share mutations until the parent
// replaces that child. Calls may reach the same child through either alias.
void nested_aliases() {
    for (std::string statement:{
            "if(a.Body.Num==null)return; alias.Num=null; Sink(a.Body.Num);",
            "if(alias.Num==null)return; a.Body.Num=null; Sink(alias.Num);"}) {
        auto m=parse("void F(Dto a){ var alias=a.Body; "+statement+" }");
        CHECK(argument(m,0).guard==Pos{} && argument(m,0).state!=State::guarded);
        auto write=source(m,m.calls[0].args[0].value,"read");
        CHECK(m.values[source(m,write,"member-write")].state==State::null_value);
    }
    for (std::string statement:{
            "a.Body=alias; if(alias.Num==null)return; Mutate(a); Sink(alias.Num);",
            "alias=a.Body; if(a.Body.Num==null)return; Mutate(alias); Sink(a.Body.Num);",
            "alias=a.Body; if(alias.Num==null)return; Mutate(a); Sink(alias.Num);"}) {
        auto m=parse("void F(Dto a,Row alias){ "+statement+" }");
        CHECK(argument(m,1).guard==Pos{} && argument(m,1).state==State::unknown);
    }
    auto twice=parse("void F(Dto a,Row b){ a.Body=b; Mutate(a); if(b.Num==null)return; Mutate(a); Sink(b.Num); }");
    CHECK(argument(twice,2).state==State::unknown && argument(twice,2).guard==Pos{});
    auto replaced=parse(R"(void F(Dto a,string x){
        var alias=a.Body;
        a.Body=new Row { Num=x };
        alias.Num=null;
        Sink(a.Body.Num);
    })");
    auto current=source(replaced,replaced.calls[0].args[0].value,"read");
    auto value=source(replaced,current,"member-write");
    CHECK(source(replaced,value,"read")==replaced.parameters[1]);
    auto old=parse(R"(void F(Dto a,Row alias){
        a.Body=alias;
        a.Body=new Row { Num=null };
        if(alias.Num==null)return;
        Mutate(a);
        Sink(alias.Num);
    })");
    CHECK(argument(old,1).state==State::guarded);
}

// Flatten nested initializers only at export, so a child reached by
// multiple paths keeps its local spelling. Cyclic aliases stay bounded.
void nested_exports() {
    auto m=parse("void F(string x){ var a=new Dto { Body=new Row { Num=x } }; Get(a); }");
    Id nested=none;
    for (auto& link:m.links) {
        if (link.relation!="member-state" || link.to!=m.calls[0].args[0].value) continue;
        if (m.values[link.from].path=="Body.Num") nested=link.from;
    }
    CHECK(nested!=none && !m.incomplete);
    auto num=source(m,nested,"read");
    CHECK(m.values[num].path=="Num");
    auto rhs=source(m,num,"member-write");
    CHECK(source(m,rhs,"read")==m.parameters[0]);
    auto cycle=parse("void F(Dto a,Dto b){ a.Body=b; b.Body=a; Save(a); }");
    int exports=0;
    for (auto& link:cycle.links) if (link.relation=="member-state") ++exports;
    CHECK(exports==2);
}

// Member joins must drop a non-dominating guard and bound large exports.
void member_boundaries() {
    auto m=parse("void F(Dto a,bool b,string x){ a.Num=x; if(b) a.Num=null; Sink(a.Num); }");
    CHECK(m.incomplete && argument(m,0).state==State::unknown);
    auto joined=source(m,m.calls[0].args[0].value,"read");
    int incoming=0;
    for (auto& link:m.links) if (link.to==joined && link.relation=="merge") ++incoming;
    CHECK(incoming==2);
    auto guarded=parse("void F(Dto a){ if(a.Num!=null) Sink(a.Num); Sink(a.Num); }");
    CHECK(argument(guarded,0).state==State::guarded && argument(guarded,1).state!=State::guarded);
    auto changed=parse("void F(Dto a){ if(a.Num==null) return; a.Num++; Sink(a.Num); }");
    CHECK(changed.incomplete && argument(changed,0).guard==Pos{});
    for (std::string modifier:{"ref","in"}) {
        auto arg=parse("void F(Dto a){ var b=a; if(b.Num==null) return; Mutate("+modifier+" a); Sink(b.Num); }");
        CHECK(argument(arg,1).state==State::unknown && argument(arg,1).guard==Pos{});
    }
    auto nested=parse("void F(Dto a){ if(a.Body.Num==null) return; Mutate(a.Body); Sink(a.Body.Num); }");
    CHECK(argument(nested,1).state==State::unknown && argument(nested,1).guard==Pos{});
    auto parent=parse("void F(Dto a,bool b){ if(a.Body.Num==null) return; if(b) a.Body=new Dto(); Sink(a.Body.Num); }");
    CHECK(parent.incomplete && parent.calls.size()==2 && argument(parent,1).guard==Pos{});
    std::string body="void F(Dto a,int x){";
    for (int i=0;i<200;++i) body+="a.F"+std::to_string(i)+"=x;";
    auto many=parse(body+"Save(a);}");
    CHECK(many.incomplete && argument(many,0).incomplete);
    int exports=0;
    for (auto& edge:many.links) if (edge.relation=="member-state") ++exports;
    CHECK(exports>0 && exports<=128);
}

// Only the latest live instance write leaves a constructor. Explicit
// initializers, name collisions and ordinary parameters remain distinct.
void constructors() {
    auto ctor=parse(R"(readonly string _name;
        static string Shared;
        public C(string name) {
            _name = null;
            this._name = name ?? throw new ArgumentNullException(nameof(name));
            Shared = name;
        })");
    CHECK(ctor.constructor && !ctor.incomplete && ctor.initializers.size()==1);
    auto write=ctor.initializers[0];
    CHECK(ctor.values[write].path=="_name" && ctor.values[write].kind==Kind::member_write);
    auto rhs=source(ctor,write,"member-write");
    CHECK(ctor.values[rhs].state==State::guarded && ctor.ensures.empty());
    CHECK(ctor.calls.size()==1 && ctor.calls[0].conditional);
    auto field=parse("string Name {get;} string F() => this.Name;");
    CHECK(field.values[source(field,field.returns.at(0),"return")].instanceRead);
    auto shadow=parse("string Name {get;} string F(string Name) => Name;");
    CHECK(!shadow.values[source(shadow,shadow.returns.at(0),"return")].instanceRead);
    auto stale=parse("string Name; string F(){ Touch(); return Name; }");
    auto& expired=stale.values[source(stale,stale.returns.at(0),"return")];
    CHECK(expired.instanceRead && expired.incomplete);
    auto overlay=parse("string Name; string F(){ Name=null; return Name; }");
    CHECK(!overlay.values[source(overlay,overlay.returns.at(0),"return")].instanceRead);
    auto captured=extract_cs({"Types.cs",R"(
        record Person(string Name, int Age);
        class Controller(Service service) { void Run(){ service.Save(); } }
        class Hidden(Service service) { Service service; }
    )"},{});
    CHECK(captured.methods.size()==4);
    auto& record=captured.methods[0];
    CHECK(record.parameters==std::vector<Id>{0,1} && record.initializers.size()==2);
    CHECK(source(record,record.initializers[1],"member-write")==1);
    CHECK(record.values[record.initializers[1]].path=="Age");
    CHECK(captured.methods[1].initializers.size()==1 && captured.methods[3].initializers.empty());
    auto& run=captured.methods[2];
    auto receiver=run.calls.at(0).receiverValue;
    CHECK(run.owner=="Controller" && run.values.at(receiver).instanceRead);
    auto m=parse("void F(string x){ var c=new C(x){ Num=Get() }; c.Run(); }");
    CHECK(m.calls.size()==3 && m.calls[0].created!=none && m.calls[1].created==none);
    auto obj=m.calls[0].created;
    CHECK(m.values[obj].name=="new" && obj!=m.calls[0].result);
    auto caller=m.calls[2].receiverValue;
    CHECK(source(m,source(m,caller,"read"),"assign")==obj);
    CHECK(m.values[source(m,caller,"member-state")].path=="Num");
}

// Interprocedural candidates require the original version at every normal
// return. The call-site marker is only a candidate for callee verification.
void guard_contracts() {
    for (std::string body:{"if(x==null)throw new Exception();",
                           "if(x!=null)return; throw new Exception();",
                           "ArgumentNullException.ThrowIfNull(x);",
                           "_ = x ?? throw new Exception();"}) {
        auto guard=parse("static void Guard(string x){ "+body+" }");
        CHECK(!guard.incomplete && guard.ensures==std::vector<Id>{0});
    }
    for (std::string body:{"void F(string x){ if(x==null)return; }",
                           "void F(string x,bool b){ if(b)return; if(x==null)throw E(); }",
                           "void F(string x){ x=Get(); if(x==null)throw E(); }",
                           "void F(ref string x){ if(x==null)throw E(); }",
                           "async void F(string x){ if(x==null)throw E(); }",
                           R"([Conditional("TEST")] static void F(string x){ if(x==null)throw E(); })",
                           "virtual void F(string x){ if(x==null)throw E(); }",
                           "string F(string x) => x ?? throw E();",
                           "void F(string x){ if(x==null)throw E(); while(b){} }"}) {
        CHECK(parse(body).ensures.empty());
    }
    auto positive=parse("void F(string x){ Guard(x); Sink(x); }");
    CHECK(argument(positive,1).priorArgument==positive.calls[0].args[0].value);
    for (std::string body:{"if(b) Guard(x);", "Guard(x); x=null;",
                           "Guard(ref x);", "Guard(x,ref x);", "var a=Guard(x);"}) {
        auto m=parse("void F(string x,bool b){ "+body+" Sink(x); }");
        CHECK(argument(m,1).priorArgument==none);
    }
}

// A hidden property or conversion can return an unrelated value. Retain
// the source operand, never the guard or write on its original property.
void cast_receivers() {
    for (std::string type:{
            "class Y : X { public new string Num { get; set; } }",
            "class Y { public string Num; public static explicit operator Y(X x) => new Y(); }"}) {
        for (std::string prefix:{"if (source.Num==null) return;", "source.Num=null;", ""}) {
            auto facts=extract_cs({"Cast.cs", "class X { public string Num { get; set; } } "+type+
                " class C { void F(X source){ "+prefix+" Sink(((Y)source).Num); } }"},{});
            CHECK(!facts.methods.empty());
            auto& method=facts.methods.back();
            CHECK(method.owner=="C" && method.calls.size()==1);
            auto& value=argument(method,0);
            CHECK(value.kind==Kind::member_read && value.path=="Num");
            CHECK(value.state==State::inherit && value.guard==Pos{});
            auto operand=source(method,method.calls[0].args[0].value,"member");
            CHECK(source(method,operand,"read")==method.parameters[0]);
            CHECK(value.castProjection);
        }
    }
    auto ordinary=parse("void F(X source){ if(source.Num==null)return; Sink((source).Num); }");
    CHECK(!argument(ordinary,0).castProjection && argument(ordinary,0).state==State::guarded);
}

// Preserve projected casts in generated resource accessors. A scalar
// conversion or suppression operator alone is never null evidence.
void projections_and_conditions() {
    auto logger=parse(R"(void F(ILogger logger) {
        var definition = ((Internal.LoggingDefinitions)logger.Definitions).LogEvent;
        if (definition == null) return;
        Sink(definition);
    })");
    CHECK(!logger.incomplete && argument(logger,0).state==State::guarded);
    auto check=source(logger,logger.calls[0].args[0].value,"read");
    auto member=source(logger,source(logger,check,"check"),"assign");
    auto parent=source(logger,member,"member");
    CHECK(logger.values[member].castProjection && !logger.values[parent].castProjection);
    CHECK(logger.values[member].path=="LogEvent" && logger.values[parent].path=="Definitions");
    CHECK(source(logger,source(logger,parent,"member"),"read")==logger.parameters[0]);
    auto prefix=parse("void F(string x,object o){ var test=o!=null; Log((int)o); Sink(x!); }");
    CHECK(argument(prefix,0).state==State::unknown);
    CHECK(argument(prefix,1).state==State::inherit && !argument(prefix,1).incomplete);
    auto both=parse("void F(string x,string y){ if(x==null || y is null)return; Sink(x,y); }");
    CHECK(argument(both,0).state==State::guarded && argument(both,0,1).state==State::guarded);
    auto flag=parse("void F(string x,bool b){ if(b && x!=null)Sink(x); Sink(x); }");
    CHECK(argument(flag,0).state==State::guarded && argument(flag,1).state==State::inherit);
    auto either=parse("void F(string x,bool b){ if(x!=null || b)Sink(x); }");
    CHECK(argument(either,0).state==State::inherit);
    auto pattern=parse("void F(string x,bool b){ if(!b)return; if(x is not {})return; Sink(x); }");
    CHECK(!pattern.incomplete && argument(pattern,0).state==State::guarded);
}

// Reachable reads must refer to the requested definition even if a field,
// loop variable or sibling declaration has the same spelling.
std::vector<Pos> reads(const Method& method,Id declaration) {
    std::vector<Pos> sites;
    for (auto& edge:method.links)
        if (edge.from==declaration && edge.relation=="read") sites.push_back(method.values[edge.to].pos);
    return sites;
}

// The collection is evaluated before introducing the iterator. The value
// after a possibly empty loop includes the initial and the accumulated sum.
void foreach_inputs() {
    auto m=parse(R"(void F(Entry[] rows, decimal start, Row output) {
    var sum = rows.Sum(row => row.Value);
    decimal total = 0;
    if (start != 0) {
        foreach (var row in rows) {
            total += row.Value * (start - row.Offset);
        }
    }
    var divisor = start + total;
    if (divisor != 0) output.Value = sum / divisor;
    Log("divisor" + $"{output.Value} = {sum} / {divisor}"
        + "divisor = start + total" + $"{divisor} = {start} + {total}");
})");
    CHECK(m.incomplete && reads(m,0)==std::vector<Pos>{{2,15},{5,29}});
    Id divisor=none;
    std::vector<Id> totals;
    for (Id i=0;i<m.values.size();++i) {
        auto& value=m.values[i];
        if (value.kind!=Kind::assignment) continue;
        if (value.name=="row") CHECK(source(m,source(m,i,"element"),"read")==0);
        if (value.name=="divisor") divisor=i;
        if (value.name=="total") totals.push_back(i);
    }
    CHECK(divisor!=none && totals.size()==2);
    CHECK(reads(m,divisor)==std::vector<Pos>{{10,9},{10,44},{11,49},{12,42}});
    auto expression=source(m,divisor,"assign");
    CHECK(m.values[expression].state==State::unknown);
    std::vector<Id> inputs;
    for (auto& edge:m.links)
        if (edge.to==expression && edge.relation=="operand") inputs.push_back(edge.from);
    CHECK(inputs.size()==2 && source(m,inputs[0],"read")==1);
    CHECK(m.values[inputs[1]].name=="total");
    auto outer=source(m,inputs[1],"read");
    Id loop=none;
    for (auto& edge:m.links)
        if (edge.to==outer && edge.relation=="merge" && edge.from!=totals.front()) loop=edge.from;
    std::vector<Id> alternatives;
    for (auto& edge:m.links)
        if (edge.to==loop && edge.relation=="merge") alternatives.push_back(edge.from);
    CHECK(alternatives==std::vector<Id>{totals.back(),totals.front()});
}

// Preserve one-based UTF-16 coordinates without treating text, escaped
// braces, another object's member or a sibling's local as a lexical read.
void interpolation_scopes() {
    auto m=parse(R"(void F(int[] rows, Row other) {
    foreach (int x in rows) Log($"🌙{x}");
    { var x = 5;
      Log("x", $"{{x}}", $"{other.x}", nameof(x)); // x
      Log($@"🌙{ @x }", @$"{x}");
    }
    { var x = 6; Log($"{x}"); }
})");
    std::vector<Id> names;
    for (Id i=0;i<m.values.size();++i)
        if (m.values[i].kind==Kind::assignment && m.values[i].name=="x") names.push_back(i);
    CHECK(names.size()==3);
    CHECK(reads(m,names[0])==std::vector<Pos>{{2,38}});
    CHECK(reads(m,names[1])==std::vector<Pos>{{5,18},{5,29}});
    CHECK(reads(m,names[2])==std::vector<Pos>{{7,25}});
    auto guard=parse("void F(string x,string[] a){ if(x==null)return; foreach(var y in a){ Sink(x); x=null; } Sink(x); }");
    CHECK(guard.incomplete && guard.calls.size()==2);
    for (auto& call:guard.calls) {
        auto& read=guard.values.at(call.args.at(0).value);
        CHECK(read.state==State::unknown && read.guard==Pos{});
    }
}

// Unknown out values must not hide an unrelated call following them.
void output_declarations() {
    auto m=parse(R"(void F(string input) {
    Get(out decimal number);
    Get(out var text);
    Relay(input, number, text);
})");
    CHECK(m.incomplete && m.calls.size()==3);
    CHECK(source(m,m.calls[2].args[0].value,"read")==m.parameters[0]);
    for (Id i=0;i<2;++i) {
        auto& output=m.calls[i].args[0];
        CHECK(output.byReference && argument(m,2,i+1).state==State::unknown);
        CHECK(source(m,m.calls[2].args[i+1].value,"read")==output.value);
    }
}

// A numeric test on either side of a short-circuit operator consumes the
// local. It cannot turn the result of an arithmetic operation into a guard.
void scalar_conditions() {
    auto m=parse(R"(long F(long x, long sign) {
    long mask = (x ^ sign) >> 63;
    long result = (x ^ mask) - mask;
    if ((sign >= 0) && (result < 0)) Fail();
    return result;
})");
    auto returned=source(m,m.returns.at(0),"return");
    auto result=source(m,returned,"read");
    CHECK(m.values[result].name=="result" && m.values[returned].guard==Pos{});
    CHECK(reads(m,result)==std::vector<Pos>{{4,25},{5,12}});
}

// Matching stubs from a second assembly must not suppress an unqualified
// self-call. An external call or two real declarations are still ambiguous.
void static_calls_with_reference() {
    ct::File source{"lib/Impl/src/Number.cs",R"(namespace N;
        public struct Number {
            static long Relay(long n) { return Copy(n, 1); }
            public static long Copy(long value, long sign) => value;
        })"};
    ct::File stub{"lib/Facades/ref/Facades.cs",R"(namespace N;
        public struct Number {
            public static long Copy(long value, long sign) => throw null;
        })"};
    ct::File consumer{"Client.cs","class Client { long Call(long x) => N.Number.Copy(x, 1); }"};
    for (bool reverse:{false,true}) {
        ct::Graph graph;
        ct::csharp({reverse ? stub : source,reverse ? source : stub,consumer},graph,{});
        CHECK(graph.cs_errors==0 && graph.edges.size()==1);
        auto& edge=graph.edges.front();
        CHECK(graph.nodes[edge.source].name=="Relay" && edge.site.name=="Copy");
        CHECK(graph.nodes[edge.target].file==source.path && graph.nodes[edge.target].line==4);
        CHECK(graph.nodes.back().name=="Call" && graph.nodes.back().unresolved.size()==1);
    }
    auto other=stub;
    other.path="lib/Other/src/Number.cs";
    for (auto pair:{std::vector<ct::File>{source,other},std::vector<ct::File>{source,stub,other}}) {
        ct::Graph graph;
        ct::csharp(pair,graph,{});
        CHECK(graph.cs_errors==0 && graph.edges.empty());
        CHECK(graph.nodes.at(1).unresolved.at(0).reason=="ambiguous");
    }
}

// Many live names plus many tests exercise the sparse branch overlay.
void scale() {
    std::string body="void F(object x) {";
    for (int i=0;i<2000;++i) body+="var x"+std::to_string(i)+" = x;";
    for (int i=0;i<2000;++i) body+="if (x!=null) Sink(x);";
    auto m=parse(body+"}");
    CHECK(!m.incomplete && m.calls.size()==2000 && m.values.size()==10001);
    auto deep=parse("void F(object x) {"+std::string(3000,'{')+"Sink(x);"+std::string(3000,'}')+"}");
    CHECK(deep.incomplete && deep.calls.empty());
}
}

int main() {
    paths();
    guards();
    scopes();
    boundaries();
    prefixes();
    hidden_writes();
    refined_inputs();
    member_inputs();
    member_versions();
    member_calls();
    member_results();
    nested_aliases();
    nested_exports();
    member_boundaries();
    constructors();
    guard_contracts();
    cast_receivers();
    projections_and_conditions();
    foreach_inputs();
    interpolation_scopes();
    output_declarations();
    scalar_conditions();
    static_calls_with_reference();
    scale();
    std::cout<<"C# local value flow passed\n";
}
