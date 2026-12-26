// Included inside Flow. LINQ describes possible elements, never cardinality.
// Even a filtered sequence may produce a default value at a terminal call.
Id pipeline_step(Index token,Id source,const char* relation,
                 Kind kind=Kind::linq,State state=State::unknown) {
    auto id=emit(token,kind,state);
    method.links.push_back({source,id,relation});
    method.values[id].incomplete |= method.values[source].incomplete;
    return id;
}

// An opaque call may return a guarded Task with a null payload. Only a
// wrapper recognized here supplies evidence about the payload itself.
Id awaited(Index token,Id source,const char* relation) {
    const auto& value=method.values[source];
    bool wrapper=value.kind==Kind::awaited &&
        (value.name=="FromResult" || value.name=="ConfigureAwait" || value.name=="AsTask");
    auto state=wrapper ? State::inherit : State::unknown;
    return pipeline_step(token,source,relation,Kind::awaited,state);
}

// Only unshadowed framework names and their fully qualified forms qualify.
// A user-defined receiver with the same spelling still needs normal dispatch.
Index task_type(const Scope& scope,Index i) const {
    auto task=i;
    if (u.at(i)=="System" && u.at(i+1)=="." && u.at(i+2)=="Threading" &&
        u.at(i+3)=="." && u.at(i+4)=="Tasks" && u.at(i+5)==".") task+=6;
    if ((u.at(task)!="Task" && u.at(task)!="ValueTask") || u.at(task+1)!=".") return cs::none;
    auto receiver=u.at(i);
    if (u.type_names.contains(u.at(task)) || u.type_names.contains(receiver) || u.aliases.contains(receiver) ||
        scope.find(receiver).declaration!=none || declaration.generics.contains(receiver)) return cs::none;
    auto fields=u.fields.find(declaration.owner);
    if (fields!=u.fields.end() && fields->second.contains(receiver)) return cs::none;
    if (task+2>=u.tokens.size() || resolved_helper(task+2)) return cs::none;
    return task;
}

// An explicit generic type often supplies the missing type of a null literal.
Id from_result(Scope& scope,Index i,Index open,Index close,unsigned depth,bool consumed) {
    auto task=task_type(scope,i);
    if (task==cs::none) return none;
    auto name=task+2;
    if (name>=open || u.at(name)!="FromResult" || u.angles(name+1,open)!=open ||
        open+1>=close || u.comma(open+1,close)!=close) return none;
    auto start=open+1;
    Argument arg;
    if (cs::word(u.at(start)) && u.at(start+1)==":") {
        arg.name=u.at(start);
        start+=2;
    }
    arg.value=expression(scope,start,close,depth+1);
    export_members(scope,arg.value);
    auto state=consumed ? State::inherit : State::unknown;
    auto result=pipeline_step(name,arg.value,"task-result",Kind::awaited,state);
    // Preserve the call site for snapshots that include the framework body.
    Invocation call{pos(name),{},result,u.join(i,name-1)};
    call.args.push_back(std::move(arg));
    call.conditional=scope.conditional;
    method.calls.push_back(std::move(call));
    return result;
}

// A scheduled lambda may be cancelled, fault or return another Task.
// Preserve its possible payload separately from the actual delegate argument.
Id run_task(Scope& scope,Index i,Index open,Index close,unsigned depth) {
    auto task=task_type(scope,i);
    if (task==cs::none || u.at(task)!="Task") return none;
    auto name=task+2;
    if (name>=open || u.at(name)!="Run" || u.angles(name+1,open)!=open) return none;
    auto end=cancellation_argument(scope,open+1,close);
    if (end==open+1 || u.comma(open+1,end)!=end) return none;
    auto lambda=selector(open+1,end);
    if (lambda.arrow==cs::none || lambda.first!=cs::none) return none;
    Scope local{&scope};
    bind_selector(local,lambda,depth,none);
    auto payload=expression(local,lambda.body,lambda.end,depth+1);
    export_members(local,payload);
    Invocation call{pos(name),{},none,u.join(i,name-1)};
    call.conditional=scope.conditional;
    call.args.push_back({emit(lambda.arrow,Kind::lambda,State::unknown)});
    if (end!=close) {
        Argument token{read(scope,close-1)};
        if (u.at(end+1)=="cancellationToken" && u.at(end+2)==":") token.name="cancellationToken";
        call.args.push_back(std::move(token));
    }
    delegate_effects(scope,local);
    auto result=pipeline_step(name,payload,"task-result",Kind::awaited);
    call.result=result;
    method.calls.push_back(std::move(call));
    return result;
}

// Never discard a side-effecting ConfigureAwait argument as a control flag.
bool await_option(const Scope& scope,Index i) const {
    auto param=scope.find(u.at(i)).declaration;
    if (param>=method.parameters.size() || method.parameters[param]!=param) return false;
    auto& type=declaration.parameters[param].type;
    return type=="bool" || type=="System.Boolean" || type=="ConfigureAwaitOptions" ||
        type=="System.Threading.Tasks.ConfigureAwaitOptions";
}

// Only an immediate await consumes a wrapper as its payload. For a
// standalone Task.FromResult(null) the Task itself must not be marked null.
Id task_operation(Scope& scope,Index i,Index end,unsigned depth,bool consumed) {
    if (depth>80) throw Unsupported{};
    while (i<end && u.at(i)=="(" && u.next(i)==end) { ++i; --end; }
    if (i>=end || u.at(end-1)!=")") return none;
    auto open=u.tokens[end-1].mate;
    if (open<i+3) return none;
    if (u.at(i)=="Task" || u.at(i)=="ValueTask" || u.at(i)=="System") {
        auto result=from_result(scope,i,open,end-1,depth,consumed);
        if (result!=none) return result;
        result=run_task(scope,i,open,end-1,depth);
        if (result!=none) return result;
    }
    auto name=u.at(open-1);
    if (u.at(open-2)!="." || helpers.callable_names.contains(name)) return none;
    // AsTask preserves the result of a known ValueTask wrapper. An arbitrary
    // object's AsTask may return unrelated data, so retain ordinary dispatch.
    if (name=="AsTask" && open+2==end) {
        if (u.at(open-3)!=")") return none;
        auto factory=u.tokens[open-3].mate;
        if (u.at(i)!="ValueTask" && !(u.at(i)=="System" && u.at(i+6)=="ValueTask")) return none;
        auto input=from_result(scope,i,factory,open-3,depth+1,consumed);
        if (input==none) return none;
        return pipeline_step(open-1,input,"task-result",Kind::awaited,
                             consumed ? State::inherit : State::unknown);
    }
    if (name!="ConfigureAwait") return none;
    auto option=open+1;
    if (u.at(option)=="continueOnCapturedContext" && u.at(option+1)==":") option+=2;
    bool flag=u.at(option)=="false" || u.at(option)=="true";
    if (option+2!=end || (!flag && !await_option(scope,option))) return none;
    Id input=none;
    if (consumed) input=task_operation(scope,i,open-2,depth+1,true);
    if (input==none) input=expression(scope,i,open-2,depth+1);
    if (!flag) read(scope,option);
    if (consumed) return awaited(open-1,input,"configure-await");
    return pipeline_step(open-1,input,"configure-await",Kind::awaited);
}

#include "lambda.inc"

// Enumerating an alias can rerun the same delegate. If it writes a
// captured receiver or the element, subsequent terminals must drop guards
// acquired even after the query was created. Fresh projections stay local.
bool deferred_member_writes=false;
bool deferred_local_writes=false;

// Never commit a lambda-local guard to the caller. The exact enumeration
// site is unknown, so invalidate now and again at potential terminals.
void delegate_effects(Scope& scope,const Scope& local) {
    bool members=local.member_cutoff!=scope.member_cutoff || !local.invalidated.empty();
    for (const auto& [key,binding]:local.members) {
        if (key.owner>=local.deferred && key.owner<method.values.size() &&
            method.values[key.owner].kind==Kind::literal) continue;
        if (binding.value!=none && method.values[binding.value].kind==Kind::member_write) {
            members=true;
            break;
        }
    }
    if (members) {
        deferred_member_writes=true;
        gap();
        forget_members(scope);
    }
    bool captures=local.cutoff!=scope.cutoff;
    for (const auto& [name,binding]:local.changes) {
        if (binding.declaration>=local.deferred) continue;
        // A check on a capture changes only the evidence, not its version.
        if (binding.value!=scope.find(name).value) captures=true;
    }
    if (captures) {
        deferred_local_writes=true;
        forget(scope);
    }
}

// A selector can return a constant or a captured value. Only its body
// produces the result, never the source collection as a second alias.
Id project(Scope& local,Index name,Index body,Index end,unsigned depth) {
    auto output=expression(local,body,end,depth+1);
    export_members(local,output);
    return pipeline_step(name,output,"project");
}

// Literals have no variable identity. Accept their normalized lexer
// categories without storing their contents or skipping executable holes.
bool predicate_literal(Index i,Index end) const {
    if (i+1!=end || interpolated(i)) return false;
    auto token=u.at(i);
    return token=="null" || token=="true" || token=="false" || token=="\"" ||
        token=="'" || token.starts_with('0');
}

// Compare a simple path at its last identifier. Preserve the receiver,
// arguments and effects of calls such as p.GetJsonPropertyName() as well.
void predicate_operand(Scope& local,Index i,Index end,unsigned depth) {
    if (predicate_literal(i,end)) return;
    auto path=tested_path(i,end);
    if (path.token!=cs::none) check_operand(local,path);
    else expression(local,i,end,depth+1);
}

// Equality consumes two independent values. Neither operand becomes
// an alias of the other, and no guard escapes a deferred predicate.
void predicate(Scope& local,Index i,Index end,unsigned depth) {
    while (i<end && u.at(i)=="(" && u.next(i)==end) { ++i; --end; }
    if (depth>80) throw Unsupported{};
    auto boolean=u.stop(i,end,{"&","|"});
    if (i<boolean && boolean+2<end && u.at(boolean+1)==u.at(boolean)) {
        predicate(local,i,boolean,depth+1);
        // The right side may not execute. Keep possible side effects, but
        // do not carry assignments from it into a subsequent query clause.
        Scope right{&local};
        right.deferred=method.values.size();
        predicate(right,boolean+2,end,depth+1);
        delegate_effects(local,right);
        return;
    }
    auto op=u.stop(i,end,{"!","="});
    if (i<op && op+2<end && u.at(op+1)=="=") {
        predicate_operand(local,i,op,depth);
        predicate_operand(local,op+2,end,depth);
        return;
    }
    condition(local,i,end,depth+1);
}

// Handle one untyped range variable with an optional where clause.
// Reject additional clauses before emitting any speculative bindings.
Id query_expression(Scope& scope,Index i,Index end,unsigned depth) {
    static const cs::Names clauses{"from","let","where","join","orderby","select","group","into"};
    if (i+4>=end || !cs::word(u.at(i+1)) || u.at(i+2)!="in") return none;
    auto first=u.stop(i+3,end,clauses);
    auto select=u.at(first)=="where" ? u.stop(first+1,end,clauses) : first;
    if (first==i+3 || select==first+1 || select+1>=end || u.at(select)!="select" ||
        u.stop(select+1,end,clauses)!=end) return none;
    auto source=expression(scope,i+3,first,depth+1);
    if (first!=select) source=pipeline_step(first,source,"filter");
    Scope local{&scope};
    local.deferred=method.values.size();
    local.conditional=true;
    bind_parameter(local,i+1,source);
    if (first!=select) predicate(local,first+1,select,depth);
    auto output=project(local,select,select+1,end,depth);
    delegate_effects(scope,local);
    return output;
}

// Strip only a parameter of known CancellationToken type from an async
// terminal. An arbitrary trailing expression might be a default element.
Index cancellation_argument(const Scope& scope,Index start,Index end) const {
    if (start>=end || !cs::word(u.at(end-1))) return end;
    auto param=scope.find(u.at(end-1)).declaration;
    if (param>=method.parameters.size() || method.parameters[param]!=param) return end;
    const auto& type=declaration.parameters[param].type;
    if (type!="CancellationToken" && type!="System.Threading.CancellationToken") return end;
    auto first=end-1;
    if (first>=start+2 && u.at(first-1)==":" && u.at(first-2)=="cancellationToken") first-=2;
    if (first==start) return start;
    return u.at(first-1)=="," ? first-1 : end;
}

// The collection selector already produces a sequence. Preserve its element
// path through flatten. An optional result selector receives separate bindings
// for the original item and each item of the selected collection.
Id select_many(Scope& scope,Index i,Index name,Index end,unsigned depth) {
    auto start=name+2;
    auto comma=u.comma(start,end);
    auto collection=selector(start,comma);
    if (collection.first==cs::none) return none;
    Selector result;
    if (comma!=end) {
        if (u.comma(comma+1,end)!=end) return none;
        result=selector(comma+1,end);
        if (result.second==cs::none) return none;
    }
    auto source=expression(scope,i,name-1,depth+1);
    Scope local{&scope};
    bind_selector(local,collection,depth,source);
    auto items=expression(local,collection.body,collection.end,depth+1);
    export_members(local,items);
    delegate_effects(scope,local);
    if (comma==end) return pipeline_step(name,items,"flatten");
    Scope pair{&scope};
    bind_selector(pair,result,depth,source,items);
    auto output=project(pair,name,result.body,result.end,depth);
    delegate_effects(scope,pair);
    return output;
}

// Resolve the receiver once. A predicate is a consumer of each element,
// not an assignment from the predicate's bool to the selected element.
Id sequence_call(Scope& scope,Index i,Index open,Index close,unsigned depth) {
    static const cs::Names materialize{"ToList","ToArray","ToHashSet","ToListAsync","ToArrayAsync"};
    static const cs::Names terminals{"First","FirstOrDefault","Last","LastOrDefault","Single",
        "SingleOrDefault","FirstAsync","FirstOrDefaultAsync","LastAsync","LastOrDefaultAsync",
        "SingleAsync","SingleOrDefaultAsync"};
    auto name=open-1;
    auto op=u.at(name);
    if (op=="SelectMany") return select_many(scope,i,name,close,depth);
    static const cs::Names ordering{"OrderBy","OrderByDescending","ThenBy","ThenByDescending"};
    bool filter=op=="Where", projection=op=="Select", order=ordering.contains(op);
    bool collection=materialize.contains(op);
    if (!filter && !projection && !order && !collection && !terminals.contains(op)) return none;
    auto end=op.ends_with("Async") ? cancellation_argument(scope,open+1,close) : close;
    bool argument=open+1!=end;
    if ((!argument && (filter || projection || order)) || (argument && collection)) return none;
    if (argument && u.comma(open+1,end)!=end) return none;
    auto lambda=argument ? selector(open+1,end) : Selector{};
    if (argument && lambda.first==cs::none) return none;
    if (lambda.second!=cs::none && !projection && !filter) return none;
    auto source=expression(scope,i,name-1,depth+1);
    if (end!=close) read(scope,close-1);
    if (argument) {
        Scope local{&scope};
        bind_selector(local,lambda,depth,source);
        if (projection) source=project(local,name,lambda.body,lambda.end,depth);
        else if (order) expression(local,lambda.body,lambda.end,depth+1);
        else predicate(local,lambda.body,lambda.end,depth);
        delegate_effects(scope,local);
        if (projection) return source;
        if (order) return pipeline_step(name,source,"order");
    }
    if (!filter) {
        if (deferred_member_writes) forget_members(scope);
        if (deferred_local_writes) forget(scope);
    }
    return pipeline_step(name,source,filter ? "filter" : "terminal");
}

// Peel one suffix using the lexer's matching delimiter. The expression
// depth bound applies to fluent chains as well as nested lambda bodies.
Id pipeline(Scope& scope,Index i,Index end,unsigned depth) {
    if (end<=i+1) return none;
    auto first=u.at(i);
    auto lambda=selector(i,end);
    if (lambda.arrow!=cs::none) return callback(scope,lambda,depth);
    if (first=="await" && width(first)==first.size() && !helpers.callable_names.contains(first)) {
        auto input=task_operation(scope,i+1,end,depth+1,true);
        if (input==none) input=expression(scope,i+1,end,depth+1);
        forget_members(scope);
        // A scheduled callback may reassign a captured local after a guard
        // taken by the caller and before the continuation resumes.
        if (deferred_local_writes) forget(scope);
        return awaited(i,input,"await");
    }
    if (first=="from") return query_expression(scope,i,end,depth);
    if (u.at(end-1)!=")") return none;
    auto open=u.tokens[end-1].mate;
    if (open<i+3) return none;
    auto task=task_operation(scope,i,end,depth,false);
    if (task!=none) return task;
    if (u.at(open-2)!="." || helpers.callable_names.contains(u.at(open-1))) return none;
    return sequence_call(scope,i,open,end-1,depth);
}
