#include "index.hpp"
#include "projection.hpp"
#include "../query.hpp"

namespace ct::trace {
namespace {
struct KeyHash {
    size_t operator()(Key k) const {
        auto hash=(uint64_t(k.method)*0x9e3779b1u+k.value)*0x85ebca6bu+k.context;
        if (!k.path.empty()) hash^=std::hash<Text>{}(k.path);
        return (hash*2+k.after)^k.omitted;
    }
};

// Tie a callee's return to the exact call that supplied its parameters.
// Without this frame, Id(null) and Id(checkedValue) would share origins.
class Contexts {
    struct Frame { Id parent,slot,depth; };
    std::vector<Frame> stack{{0,none,0}};
    std::unordered_map<uint64_t,Id> index;
public:
    Id slot(Id id) const { return stack[id].slot; }
    Id pop(Id id) const { return stack[id].parent; }
    Id push(Id id,Id slot) {
        if (stack[id].depth>=64) return none;
        auto key=(uint64_t(id)<<32)|slot;
        if (auto it=index.find(key);it!=index.end()) return it->second;
        for (auto i=id;i;i=stack[i].parent)
            if (stack[i].slot==slot) return none;
        Id next=Id(stack.size());
        stack.push_back({id,slot,stack[id].depth+1});
        index.emplace(key,next);
        return next;
    }
};

// The C# binder has already selected the overload. An extension invoked via
// an instance consumes position zero. A static invocation supplies it explicitly.
Id formal(const Method& from,const Method& callee,const Invocation& call,Id index) {
    const auto& arg=call.args[index];
    if (arg.byReference) return none;
    Id offset=callee.extension && call.receiverValue!=none;
    if (callee.extension && !offset && call.args.size()<callee.parameters.size()) return none;
    // A forwarded array of the same declared type stays a single value.
    // A guard on one expanded params element says nothing about the array.
    auto count=callee.parameters.size();
    if (callee.variadic && count) {
        bool forwarded=false;
        if (!callee.arrayType.empty() && from.arrayType==callee.arrayType &&
            arg.value!=none && call.args.size()==count) {
            const auto& v=from.values[arg.value];
            forwarded=v.kind==Kind::read && v.name==from.values[from.parameters.back()].name;
        }
        if (!forwarded) --count;
    }
    if (arg.name.empty()) return index+offset<count?callee.parameters[index+offset]:none;
    for (Id i=offset;i<count;++i) {
        auto id=callee.parameters[i];
        if (callee.values[id].name==arg.name) return id;
    }
    return none;
}

// One directed work queue for all roots. Do not change direction at a join:
// the siblings of a value flowing into the same method are not its effects.
class Walk {
    const Snapshot& graph;
    Lookup lookup;
    Contexts contexts;
    Projections projections;
    struct Exclusion { Id previous; Text path; };
    std::vector<Exclusion> exclusions;
    const Request& request;
    Report report;
    std::unordered_map<Key,Id,KeyHash> ids;
    struct Step { Id row; bool back; };
    std::vector<Step> queue;

    // Count edges examined, including ambiguous candidates, before following
    // them. A truncated search cannot certify coverage of the remaining paths.
    bool spend() {
        if (report.visited<request.budget) {
            ++report.visited;
            return true;
        }
        report.exhausted=true;
        return false;
    }

    // In a combined search a missing consumer does not change the evidence
    // already obtained for the input. Keep each direction's gap separate.
    void uncertain(Step step,Text reason="unresolved-flow") {
        auto& row=report.nodes[step.row];
        auto& gap=step.back ? row.gap : row.effectGap;
        if (gap.empty()) gap=reason;
        if (step.back) row.uncertain=true;
        else row.incompleteEffects=true;
        report.partial=true;
    }

    // Report why evidence is unavailable, independent of the inferred origin.
    static Text gap_for(const Value& value) {
        if (value.state!=State::unknown) return "incomplete-prefix";
        if (value.kind==Kind::linq) return "sequence-element";
        if (value.kind==Kind::lambda) return "lambda-input";
        if (value.kind==Kind::awaited) return "task-payload";
        if (value.kind==Kind::sink) return "persistence-candidate";
        if (!value.path.empty()) return "unknown-member";
        if (value.kind==Kind::unknown) return "unsupported-expression";
        return "unknown-version";
    }

    // Only schedule the same (method, value, call context, direction) once.
    Id insert(Key key) {
        auto [it,fresh]=ids.try_emplace(key,Id(report.nodes.size()));
        if (fresh) {
            const auto& method=*lookup.method(key.method);
            auto& value=method.values.at(key.value);
            report.nodes.push_back({key,&value});
            if (value.incomplete || value.state==State::unknown) uncertain({it->second,true},gap_for(value));
        }
        return it->second;
    }

    void schedule(Id id,bool back) {
        unsigned flag=back?1:2;
        auto& visited=report.nodes[id].directions;
        if (visited&flag) return;
        visited|=flag;
        queue.push_back({id,back});
    }

    // Every reported edge follows value flow, regardless of query direction.
    void connect(Step step,Key next,Text relation,Pos call={}) {
        if (next.path.size()>1024) return uncertain(step);
        Id target=insert(next);
        if (step.back && !(report.nodes[target].directions&1)) report.nodes[target].via=step.row;
        schedule(target,step.back);
        if (step.back) report.edges.push_back({target,step.row,relation,call,true});
        else report.edges.push_back({step.row,target,relation,call,false});
    }

    #include "instance.inc"

    // Walk from a parameter to actual arguments, or a returned value back to
    // its consumers. A prior descent restricts the walk to one matching site.
    void caller(Step step,Id slot,const Method& callee,Id output) {
        const auto key=report.nodes[step.row].key;
        auto site=graph.call(slot);
        auto relation=edge_relation(graph.text(site.reason));
        if (relation!="calls" && relation!="dispatches_to") return;
        if (relation=="dispatches_to") uncertain(step,"dispatch-candidate");
        Pos pos{site.line,site.column};
        auto call=lookup.invocation(site.source,pos);
        if (!call) return uncertain(step,"missing-invocation");
        Id context=contexts.pop(key.context);
        auto& value=callee.values[key.value];
        if (step.back && value.instanceRead) {
            if (call->receiverValue==none) return uncertain(step,"unbound-receiver");
            auto path=projections.prepend(value.path,key.path);
            return connect(step,{site.source,call->receiverValue,context,path},"receiver",pos);
        }
        if (!step.back && callee.constructor && output==none && !value.path.empty()) {
            if (call->created==none) return uncertain(step,"unbound-constructor");
            if (!key.path.empty()) uncertain(step,"constructor-alias");
            auto path=projections.prepend(value.path,key.path);
            return connect(step,{site.source,call->created,context,path},"initialize",pos);
        }
        if (!step.back && output==none) {
            if (call->result!=none) connect(step,{site.source,call->result,context,key.path},"result",pos);
            return;
        }
        auto parameter=step.back ? key.value : output;
        if (parameter==receiverSlot || (callee.extension && call->receiverValue!=none &&
            !callee.parameters.empty() && parameter==callee.parameters.front())) {
            if (call->receiverValue==none) return uncertain(step,"unbound-receiver");
            if (step.back)
                return connect(step,{site.source,call->receiverValue,context,key.path},"argument",pos);
            auto path=projections.prepend(value.path,key.path);
            return connect(step,{site.source,call->receiverValue,context,path,true,key.omitted},"write-back",pos);
        }
        for (Id i=0;i<call->args.size();++i) {
            if (formal(*lookup.method(site.source),callee,*call,i)!=parameter) continue;
            if (call->args[i].value==none) break;
            auto path=key.path;
            if (!step.back) path=projections.prepend(callee.values[key.value].path,path);
            connect(step,{site.source,call->args[i].value,context,path,!step.back,key.omitted},
                    step.back ? "argument" : "write-back",pos);
            return;
        }
        uncertain(step,"argument-mapping");
    }

    void incoming(Step step,const Method& method,Id output=none) {
        auto key=report.nodes[step.row].key;
        if (key.context) {
            if (spend()) caller(step,contexts.slot(key.context),method,output);
            return;
        }
        auto vertex=graph.node(key.method);
        if (step.back && method.values[key.value].instanceRead && recursive_receiver(step))
            return uncertain(step,"recursive-receiver");
        if (!vertex.incoming && (method.values[key.value].instanceRead ||
            (!step.back && method.constructor && output==none))) return injected(step,method);
        for (Id i=0;i<vertex.incoming && spend();++i)
            caller(step,graph.incoming(vertex.reverse+i),method,output);
    }

    // Enter one call on the way to the parameter or to its return statements.
    void callee(Step step,const Invocation& call,Id arg) {
        auto key=report.nodes[step.row].key;
        auto vertex=graph.node(key.method);
        bool found=false;
        for (Id i=0;i<vertex.count;++i) {
            auto slot=vertex.first+i;
            auto site=graph.call(slot);
            if (Pos{site.line,site.column}!=call.pos) continue;
            if (!spend()) return;
            if (site.target==unknown) continue;
            auto relation=edge_relation(graph.text(site.reason));
            if (relation!="calls" && relation!="dispatches_to") continue;
            if (relation=="dispatches_to" || found) uncertain(step,"dispatch-candidate");
            found=true;
            auto target=lookup.method(site.target);
            auto frame=contexts.push(key.context,slot);
            if (!target || !frame || frame==none) {
                uncertain(step,target ? "recursive-call" : "missing-body");
                continue;
            }
            if (key.after) {
                Id param=receiverSlot;
                if (call.receiverValue!=key.value)
                    param=formal(*lookup.method(key.method),*target,call,arg);
                else if (target->extension)
                    param=target->parameters.empty()?none:target->parameters.front();
                if (param==none) return uncertain(step,"argument-mapping");
                write_back(step,*target,site.target,frame,param,call.pos);
            } else if (step.back && call.created==key.value) {
                initialized(step,*target,site.target,frame,call.pos);
            } else if (!step.back && call.receiverValue==key.value) {
                receiver_uses(step,*target,site.target,frame,call.pos);
            } else if (step.back) {
                // A stopped scan might have missed additional return statements.
                if (target->returns.empty() || target->incomplete) uncertain(step,"incomplete-return");
                for (auto value:target->returns) {
                    if (!spend()) return;
                    connect(step,{site.target,value,frame,key.path,false,key.omitted},"result",call.pos);
                }
            } else {
                auto param=formal(*lookup.method(key.method),*target,call,arg);
                if (param==none) uncertain(step,"argument-mapping");
                else {
                    connect(step,{site.target,param,frame,key.path},"argument",call.pos);
                    pass_through(step,*target,param);
                }
            }
        }
        // Task.FromResult can be external. Its direct payload edge still
        // describes the effect when no framework body is present.
        if (!found && (call.result==none ||
            lookup.method(key.method)->values[call.result].kind!=Kind::awaited)) uncertain(step,"unresolved-call");
    }

    // A wildcard may retain older sibling fields without reviving a field
    // that a later call definitely replaced. Share list tails across rows.
    Id omit(Id previous,Text path) {
        exclusions.push_back({previous,path});
        return Id(exclusions.size()-1);
    }

    // Stop at the first overwritten ancestor. Count every match attempt
    // against the same request budget as ordinary graph edges.
    bool superseded(Id id,Text path) {
        for (;id!=none;id=exclusions[id].previous) {
            if (!spend() || Projections::matches(path,exclusions[id].path)) return true;
        }
        return false;
    }

    // Inspect the parameter's escaping writes in the matching call frame.
    // A partial or conditional update may leave the old value in place.
    void write_back(Step step,const Method& target,Id owner,Id frame,Id param,Pos pos) {
        auto key=report.nodes[step.row].key;
        bool written=false;
        bool definite=target.normalExits==1 && !target.incomplete;
        Id replaced=key.omitted;
        for (auto [parameter,value]:target.exits) {
            if (!spend()) return;
            if (parameter!=param) continue;
            auto& name=target.values[value].path;
            if (key.path!="*" && !Projections::matches(key.path,name)) continue;
            if (superseded(key.omitted,name)) continue;
            if (definite && key.path=="*") replaced=omit(replaced,name);
            connect(step,{owner,value,frame,Projections::tail(key.path,name)},"write-back",pos);
            written=true;
        }
        if (written && definite && key.path!="*") return;
        key.omitted=replaced;
        if (target.incomplete || !target.normalExits || written ||
            (param==receiverSlot && target.receiverEscaped)) uncertain(step,"uncertain-write");
        key.after=false;
        connect(step,key,"prior-state");
    }

    // Mirror prior-state edges for a forward query. Do not carry a value
    // past an unconditional replacement of this exact field.
    void pass_through(Step step,const Method& target,Id param) {
        auto key=report.nodes[step.row].key;
        if (key.path.empty()) return;
        auto& method=*lookup.method(key.method);
        if (!method.values[key.value].postCallUses) return;
        if (target.incomplete || target.normalExits!=1) uncertain(step,"uncertain-write");
        else for (auto [parameter,value]:target.exits) {
            if (!spend()) return;
            if (parameter==param && Projections::matches(key.path,target.values[value].path)) return;
        }
        if (param==receiverSlot && target.receiverEscaped) uncertain(step,"uncertain-write");
        key.after=true;
        connect(step,key,"prior-state");
    }

    // A reaching local write wins over previous calls. When an argument
    // has already escaped, inspect its post-call state before any older copy.
    enum class Origin { original, post_call, written };
    struct Selection { Origin source=Origin::original; size_t length=0; Id omitted=none; };
    Selection origin(const Method& method,Id id,Text path,Id omitted=none) {
        if (path.empty()) return {};
        Selection result{Origin::original,0,omitted};
        if (!method.values[id].memberInputs) return result;
        for (auto i=method.values[id].input;i!=none;i=method.links[i].nextInput) {
            if (!spend()) return {Origin::written};
            const auto& link=method.links[i];
            const auto& prefix=method.values[link.from].path;
            if (link.relation=="member-state" && path=="*")
                result.omitted=omit(result.omitted,prefix);
            if (link.relation=="member-state" && prefix.size()>result.length &&
                Projections::matches(path,prefix))
                result={Origin::written,prefix.size()};
            if (link.relation=="after-call" && !result.length) result.source=Origin::post_call;
        }
        return result;
    }

    // Match one local link in either direction. Carry the selected field
    // through copies, arguments and returns until an actual read or write.
    void local(Step step,const Method& m,const Link& link,Selection input) {
        auto key=report.nodes[step.row].key;
        auto path=key.path;
        Text relation=link.relation;
        auto& from=m.values[link.from];
        auto& to=m.values[link.to];
        bool after=relation=="after-call" || relation=="after-member";
        if (!step.back && key.after!=after) return;
        if (relation=="member" || relation=="after-member") {
            if (step.back) path=projections.prepend(to.path,path);
            else {
                if (!path.empty() && !Projections::matches(path,to.path)) return;
                path=Projections::tail(path,to.path);
            }
        } else if (relation=="member-state") {
            if (step.back) {
                if (superseded(key.omitted,from.path)) return;
                if (path!="*" && (from.path.size()!=input.length || !Projections::matches(path,from.path))) return;
                path=Projections::tail(path,from.path);
            } else {
                bool nested=!path.empty();
                path=projections.prepend(from.path,path);
                if (nested && origin(m,link.to,path).length>from.path.size()) return;
            }
        } else if (relation=="track") {
            path=step.back ? "*" : "";
        } else if (relation=="flush") {
            path={};
        } else {
            if (after && path.empty()) return;
            if (!step.back) input=origin(m,link.to,path);
            if (input.source==Origin::written || (input.source==Origin::post_call && !after)) return;
            if (path!="*" && !path.empty()) {
                bool item=Projections::item(relation,to.name);
                if (item || relation=="project") {
                    if (item==step.back) path=projections.prepend("[]",path);
                    else if (Projections::matches(path,"[]")) path=Projections::tail(path,"[]");
                    else return;
                }
            }
        }
        auto value=step.back?link.from:link.to;
        auto omitted=path=="*" ? input.omitted : none;
        connect(step,{key.method,value,key.context,path,step.back && after,omitted},relation);
    }

    // A post-call value has a different set of consumers from the argument
    // at entry. A return value is another independent channel.
    void expand(Step step) {
        auto key=report.nodes[step.row].key;
        auto& method=*lookup.method(key.method);
        const auto& value=method.values[key.value];
        if (step.back && key.after) {
            auto call=value.receiverOf!=none ? value.receiverOf : value.argumentOf;
            if (call==none) return uncertain(step,"missing-invocation");
            return callee(step,method.calls[call],value.argument);
        }
        if (!step.back && method.incomplete) uncertain(step,"incomplete-method");
        proven_guard(step,method,value);
        auto input=step.back ? origin(method,key.value,key.path,key.omitted) : Selection{};
        if (value.staleMembers && !key.path.empty() && input.source==Origin::original)
            uncertain(step,"unknown-mutation");
        auto index=step.back?value.input:value.output;
        while (index!=none) {
            const auto& link=method.links[index];
            if (!spend()) return;
            local(step,method,link,input);
            index=step.back?link.nextInput:link.nextOutput;
        }
        if (key.after || report.exhausted) return;
        if ((step.back && (value.kind==Kind::parameter || value.instanceRead)) ||
            (!step.back && value.kind==Kind::returned))
            incoming(step,method);
        if (step.back && value.createdBy!=none && !key.path.empty() && input.source==Origin::original)
            callee(step,method.calls[value.createdBy],none);
        if (!step.back && value.receiverOf!=none)
            callee(step,method.calls[value.receiverOf],none);
        if (!step.back && !value.path.empty()) {
            if (method.constructor &&
                std::find(method.initializers.begin(),method.initializers.end(),key.value)!=method.initializers.end())
                incoming(step,method);
            for (auto [parameter,written]:method.exits) {
                if (!spend()) return;
                if (written==key.value) {
                    incoming(step,method,parameter);
                    break;
                }
            }
        }
        // A known wrapper's payload is already represented locally. Keep
        // its invocation indexed for queries starting inside the framework.
        if (step.back && value.kind==Kind::awaited) return;
        auto call=step.back?value.resultOf:value.argumentOf;
        if (!report.exhausted && call!=none)
            callee(step,method.calls[call],step.back?none:value.argument);
    }

public:
    Walk(Source& source,const Request& input):graph(source.graph()),lookup(source),request(input) {}

    // Resolve every point before exposing any result to the caller.
    void run(std::ostream& out,Source& source) {
        auto before=source.parsed();
        lookup.prepare(request.points);
        for (auto& point:request.points) {
            auto id=insert(lookup.seed(point));
            report.roots.push_back(id);
            if (request.direction!=Direction::forward) schedule(id,true);
            if (request.direction!=Direction::backward) schedule(id,false);
        }
        for (size_t i=0;i<queue.size() && !report.exhausted;++i) expand(queue[i]);
        report.write(graph,request,source.parsed()-before,out);
    }
};
}

struct Session::Impl {
    Source source;
    Impl(const fs::path& folder,Loader loader):source(folder,std::move(loader)) {}
};

Session::Session(const fs::path& folder,Loader read):impl(std::make_unique<Impl>(folder,std::move(read))) {}
Session::~Session()=default;

// An immutable session can answer many cursor requests over one generation.
void Session::query(const Request& request,std::ostream& out) {
    if (request.points.empty() || request.points.size()>64 || !request.budget || request.budget>100000)
        throw std::invalid_argument("trace requires 1..64 points and budget 1..100000");
    Walk(impl->source,request).run(out,impl->source);
}
}
