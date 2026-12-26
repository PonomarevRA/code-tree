// Included in Walk. Preserve one call frame for the receiver, just as
// for ordinary arguments. An extension has an explicit first parameter.
void receiver_uses(Step step,const Method& target,Id owner,Id frame,Pos pos) {
    auto key=report.nodes[step.row].key;
    if (target.extension && !target.parameters.empty()) {
        connect(step,{owner,target.parameters.front(),frame,key.path},"argument",pos);
        pass_through(step,target,target.parameters.front());
        return;
    }
    if (target.incomplete) uncertain(step,"incomplete-method");
    pass_through(step,target,receiverSlot);
    for (Id id:target.reads) {
        if (!spend()) return;
        Text field=target.values[id].path;
        if (!key.path.empty() && !Projections::matches(key.path,field) &&
            !Projections::matches(field,key.path)) continue;
        connect(step,{owner,id,frame,Projections::tail(key.path,field)},"receiver",pos);
    }
}

// Object identity and the value of a member are separate channels. A
// constructor contributes only assignments that reach a normal exit.
void initialized(Step step,const Method& target,Id owner,Id frame,Pos pos) {
    auto key=report.nodes[step.row].key;
    if (!target.constructor) return uncertain(step,"unbound-constructor");
    if (target.incomplete || target.normalExits!=1) uncertain(step,"conditional-initializer");
    bool found=false;
    for (Id id:target.initializers) {
        if (!spend()) return;
        Text field=target.values[id].path;
        if (key.path!="*" && !Projections::matches(key.path,field)) continue;
        if (superseded(key.omitted,field)) continue;
        found=true;
        auto nested=Projections::tail(key.path,field);
        // Capturing a reference does not freeze its fields. The caller or
        // constructor can still mutate them through a separate alias.
        if (!nested.empty()) uncertain(step,"constructor-alias");
        connect(step,{owner,id,frame,nested},"initialize",pos);
    }
    if (!found && key.path!="*") uncertain(step,"unbound-member");
}

// An open-ended walk has no active call frame. Traversing e.g. parent.Read()
// repeatedly grows the projection without revisiting the exact same key.
// Only inspect this branch, never another root or an independent instance.
bool recursive_receiver(Step step) const {
    const auto& row=report.nodes[step.row];
    if (row.key.path.empty()) return false;
    auto previous=row.via;
    for (unsigned depth=0;previous!=none && depth<64;++depth) {
        const auto& ancestor=report.nodes[previous];
        if (ancestor.key.method==row.key.method && ancestor.key.value==row.key.value &&
            !ancestor.key.context && ancestor.key.path.size()<row.key.path.size()) return true;
        previous=ancestor.via;
    }
    return false;
}

// Without a caller the container's activation is unknown. Expose possible
// injections only within the declaring type and file, never as a proof.
// A known construction site must be followed through its actual receiver.
void injected(Step step,const Method& method) {
    auto key=report.nodes[step.row].key;
    uncertain(step,"unbound-receiver");
    if (method.owner.empty() || key.context) return;
    auto& file=lookup.unit(key.method);
    auto path=projections.prepend(method.values[key.value].path,key.path);
    for (Id m:file.receivers) {
        if (!spend()) return;
        auto& peer=file.methods[m];
        if (peer.constructor!=step.back || peer.owner!=method.owner) continue;
        auto owner=lookup.sibling(key.method,file,peer);
        if (graph.node(owner).incoming) continue;
        for (auto id:step.back?peer.initializers:peer.reads) {
            if (!spend()) return;
            Text field=peer.values[id].path;
            if (!Projections::matches(path,field) &&
                (step.back || !Projections::matches(field,path))) continue;
            connect(step,{owner,id,0,Projections::tail(path,field)},"injection-candidate");
        }
    }
}

// The extractor intersects the original parameter versions at every
// normal exit. A conditional invocation, dispatch alternative, opaque
// body or re-assignment must not establish a caller-side guard.
void proven_guard(Step step,const Method& method,const Value& value) {
    auto key=report.nodes[step.row].key;
    if (!step.back || value.priorArgument==none || value.state!=State::inherit ||
        !key.path.empty() || value.incomplete) return;
    auto& arg=method.values[value.priorArgument];
    if (arg.argumentOf==none || arg.incomplete) return;
    auto& call=method.calls[arg.argumentOf];
    if (call.conditional) return;
    auto vertex=graph.node(key.method);
    Id owner=none;
    for (Id i=0;i<vertex.count;++i) {
        auto site=graph.call(vertex.first+i);
        if (Pos{site.line,site.column}!=call.pos) continue;
        if (!spend() || site.target==unknown || owner!=none ||
            edge_relation(graph.text(site.reason))!="calls") return;
        owner=site.target;
    }
    if (owner==none) return;
    auto target=lookup.method(owner);
    if (!target || !target->normalExits || target->incomplete || target->ensures.empty()) return;
    auto param=formal(method,*target,call,arg.argument);
    if (std::find(target->ensures.begin(),target->ensures.end(),param)==target->ensures.end()) return;
    auto& row=report.nodes[step.row];
    row.guardCall=call.pos;
    row.guardTarget=owner;
    connect(step,{key.method,value.priorArgument,key.context},"guard-call",call.pos);
}
