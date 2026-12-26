// Only binding attributes on the parameter count. Attribute arguments,
// aliases on types and identifiers in defaults are not binding evidence.
bool http_parameter(Index i,Index end) const {
    static const cs::Names attrs{"FromBody","FromQuery","FromRoute","FromForm","FromHeader"};
    while (i<end && u.at(i)=="[") {
        auto close=u.tokens[i].mate;
        if (close>=end) return false;
        auto start=i+1;
        if (u.at(start)=="param" && u.at(start+1)==":") start+=2;
        while (start<close) {
            auto limit=u.comma(start,close);
            auto token=u.stop(start,limit,{"("});
            if (token>start) {
                auto attr=u.at(token-1);
                if (attr.ends_with("Attribute")) attr.remove_suffix(9);
                if (attrs.contains(attr)) return true;
            }
            start=limit+1;
        }
        i=close+1;
    }
    return false;
}

// The receiver version survives direct aliases, independent of local guards.
std::map<Id,Id> owners;
Id owner_of(Id value) const {
    auto found=owners.find(value);
    return found==owners.end() ? value : found->second;
}

// An opaque operation can invalidate fields without writing locals.
void forget_members(Scope& scope) {
    scope.member_cutoff=method.values.size();
}

// Reserve an identity for the current instance, distinct from all locals.
static constexpr Id instance=receiverSlot;
struct Access {
    Member key;
    Id receiver=none; // A prior write can replace the prefix of a nested path.
};

// An unqualified name denotes a field only when declared in this unit.
bool field(const Scope& scope,Index i) const {
    auto fields=u.fields.find(declaration.owner);
    return fields!=u.fields.end() && fields->second.contains(u.at(i)) &&
        scope.find(u.at(i)).declaration==none;
}

// The declaring type must provide one non-static, unambiguous member.
// An unknown or inherited name cannot identify a constructor write here.
const cs::Field* instance_field(View name) const {
    if (declaration.is_static) return nullptr;
    auto fields=u.fields.find(declaration.owner);
    if (fields==u.fields.end()) return nullptr;
    auto item=fields->second.find(name);
    if (item==fields->second.end() || item->second.is_static || item->second.type.empty()) return nullptr;
    return &item->second;
}

// Class parameters survive as lexical captures. A record also synthesizes
// public properties, unless an explicit declaration replaced that slot.
void primary_writes(Index open,const std::vector<Index>& names) {
    auto key=open;
    while (key && open-key<260 && u.at(key)!="class" && u.at(key)!="struct" && u.at(key)!="record") --key;
    bool record=u.at(key)=="record" || u.at(key-1)=="record";
    Scope captures;
    for (Id i=0;i<names.size();++i) {
        auto name=u.at(names[i]);
        auto field=instance_field(name);
        if (!field || (!field->lexical && !record) || declaration.parameters[i].passing) continue;
        auto write=write_member(captures,{instance,std::string(name)},names[i],method.parameters[i]);
        method.initializers.push_back(write);
    }
}

// Only a local or a single declared instance field is a direct receiver.
// Keep a gap on an uncertain receiver local to that occurrence.
Id receiver_value(const Scope& scope,Index begin,Index name) {
    if (name==begin+2 && scope.find(u.at(begin)).value!=none) return read(scope,begin);
    auto root=u.at(begin)=="this" ? begin+2 : begin;
    if (root+2!=name || !instance_field(u.at(root)) || (root==begin && !field(scope,root))) return none;
    return read_member(scope,begin,root,access(scope,begin,root),Kind::member_read,true);
}

// Only a contiguous dotted path has a stable local identity.
Index path_last(Index i,Index end) const {
    if (i>=end || !cs::word(u.at(i))) return cs::none;
    while (i+2<end && u.at(i+1)=="." && cs::word(u.at(i+2))) i+=2;
    return i;
}

// Calls can change their arguments' members without rebinding a local.
Escape escape(const Scope& scope,Id owner) const {
    for (auto frame=&scope;frame;frame=frame->parent) {
        auto it=frame->invalidated.find(owner);
        if (it!=frame->invalidated.end()) return it->second;
    }
    return {};
}

// Preserve the last explicit assignment even if a later opaque operation
// makes its value uncertain. The object it referenced can still escape.
Binding last_binding(const Scope& scope,const Member& key) const {
    for (auto frame=&scope;frame;frame=frame->parent) {
        auto it=frame->members.find(key);
        if (it!=frame->members.end()) return it->second;
    }
    return {};
}

// Skip versions preceding a possible write. Deferred lambda captures
// retain their origin but cannot inherit an eager guard.
Binding lookup(const Scope& scope,const Member& key) const {
    auto b=last_binding(scope,key);
    auto version=b.evidence==none ? b.value : b.evidence;
    if (version==none) return {};
    auto limit=std::max({scope.cutoff,scope.member_cutoff,escape(scope,key.owner).cutoff});
    if (version<limit) return {};
    if (version<scope.deferred)
        return {b.declaration,b.value,State::unknown,{},none,b.owner};
    return b;
}

// A local copy of a projected member denotes the same object until its
// parent path is rebound. Preserve the old copy's identity after a rebind.
const Member* live_origin(const Scope& scope,Id owner) const {
    auto found=member_origins.find(owner);
    if (found==member_origins.end()) return nullptr;
    auto& origin=found->second;
    for (size_t end=origin.path.find('.');;end=origin.path.find('.',end+1)) {
        auto b=last_binding(scope,{origin.owner,origin.path.substr(0,end)});
        if (b.value!=none && b.value>owner) return nullptr;
        if (end==std::string::npos) break;
    }
    return &origin;
}

// Resolve aliases and parent replacements one segment at a time. A fixed
// path bound also limits repeated string copies on generated member chains.
Access access(const Scope& scope,Index first,Index last) const {
    if (last<first || last-first>32) throw Unsupported{};
    Index start=first+2;
    Id owner=instance;
    if (field(scope,first)) start=first;
    else if (u.at(first)!="this") {
        auto receiver=scope.find(u.at(first));
        owner=receiver.owner==none ? receiver.value : receiver.owner;
    }
    Access slot{{owner,{}}};
    if (auto origin=live_origin(scope,owner)) {
        slot.key=*origin;
        if (origin->owner!=instance) slot.receiver=origin->owner;
    }
    for (Index i=start;i<=last;i+=2) {
        if (!slot.key.path.empty()) slot.key.path+='.';
        slot.key.path+=u.at(i);
        if (slot.key.path.size()>1024) throw Unsupported{};
        if (i==last) break;
        auto prefix=lookup(scope,slot.key);
        if (prefix.value!=none) {
            slot.receiver=prefix.value;
            auto receiver=prefix.owner==none ? prefix.value : prefix.owner;
            slot.key={receiver,{}};
        }
    }
    return slot;
}

// A read without a local write projects the requested path from its
// receiver. Crossing an opaque call requires a separate, uncertain edge.
Id read_member(const Scope& scope,Index first,Index last,const Access& slot,Kind kind,bool receiver=false) {
    const auto& key=slot.key;
    auto b=lookup(scope,key);
    auto input=b.evidence==none ? b.value : b.evidence;
    auto relation=kind==Kind::check ? "check" : "read";
    bool from_instance=false;
    if (input==none) {
        auto prior=escape(scope,key.owner);
        relation="member";
        if (prior.cutoff && prior.cutoff>=scope.cutoff) {
            relation="after-member";
            input=prior.argument;
            b.state=State::unknown;
        } else if (slot.receiver!=none) input=slot.receiver;
        else if (key.owner!=instance && key.owner!=none) input=read(scope,first);
        from_instance=input==none && key.owner==instance &&
            instance_field(View(key.path).substr(0,key.path.find('.')));
        bool pristine=from_instance && !scope.cutoff && !scope.member_cutoff && !scope.deferred && !prior.cutoff;
        if ((!pristine && input==none) || key.owner<std::max(scope.deferred,scope.member_cutoff))
            b.state=State::unknown;
    }
    if (!receiver && b.state==State::unknown) method.incomplete=true;
    auto id=emit(last,kind,b.state,{},b.guard);
    method.values[id].path=key.path;
    method.values[id].instanceRead=from_instance;
    if (input!=none) {
        method.links.push_back({input,id,relation});
        method.values[id].incomplete|=method.values[input].incomplete;
    }
    if (b.owner!=none) owners[id]=b.owner;
    else if (key.owner!=none && kind==Kind::member_read) member_origins[id]=key;
    return id;
}

// A call result has a fresh identity. A projected path does not imply
// that evaluating the same call again returns the same receiver.
Id result_member(Scope& scope,Index i,Index end,unsigned depth) {
    if (end<i+4 || !cs::word(u.at(end-1))) return none;
    auto first=end-1;
    while (first>=i+2 && u.at(first-1)=="." && cs::word(u.at(first-2))) first-=2;
    if (first<i+3 || u.at(first-1)!="." || u.at(first-2)!=")") return none;
    if (end-first>33) throw Unsupported{};
    // Preserve the operand of a cast as the source of the projection.
    auto begin=i, limit=first-1;
    if (u.at(i)=="(" && u.next(i)==limit && u.at(i+1)=="(") {
        auto after=u.next(i+1);
        if (after<limit-1 && local(i+2,after-1) && path_last(after,limit-1)==limit-2) {
            begin=after;
            --limit;
        }
    }
    auto result=expression(scope,begin,limit,depth+1);
    // A conversion can construct a new object or select a hidden member.
    // Give this projection its own identity, isolated from source writes.
    bool cast=begin!=i;
    Access slot{{cast ? result : owner_of(result),u.join(first,end)},result};
    auto member=read_member(scope,i,end-1,slot,Kind::member_read);
    method.values[member].castProjection=cast;
    return member;
}

// Anchor writes at the lvalue identifier after evaluating the RHS.
Id write_member(Scope& scope,const Member& key,Index name,Id input) {
    auto id=emit(name,Kind::member_write);
    method.values[id].path=key.path;
    method.values[id].incomplete|=method.values[input].incomplete;
    method.links.push_back({input,id,"member-write"});
    scope.members[key]={id,id,State::inherit,{},none,owner_of(input)};
    if (key.owner<method.parameters.size() || (key.owner==instance && !method.constructor))
        written_parameters.insert(key.owner);
    return id;
}

// A guard's own node has the state before comparison. Export the refined
// read for this branch without changing that shared incoming evidence.
Id snapshot(const Binding& binding,const std::string& path) {
    auto input=binding.evidence==none ? binding.value : binding.evidence;
    if (binding.evidence==none && method.values[input].path==path) return input;
    auto id=static_cast<Id>(method.values.size());
    auto value=method.values[input];
    value.path=path;
    value.kind=Kind::member_read;
    value.guard=binding.guard;
    value.state=binding.state;
    method.values.push_back(std::move(value));
    method.links.push_back({input,id,"read"});
    return id;
}

std::set<Id> written_parameters;
size_t remaining_exports=32768;

// Traverse a bounded set of visible fields. Distinct paths to an object
// are useful projections, but a cycle must not expand into infinite paths.
struct Walk {
    bool escaping=false;
    size_t left=128;
    std::set<Id> ancestors;
};

// Only escaping objects may reuse historical references. Exported values
// always come from the current version and its dominating evidence.
template<class Visit>
bool walk_members(const Scope& scope,Id owner,const std::string& prefix,Walk& walk,Visit& visit) {
    // Most arguments have no member state. Find the first matching
    // overlay before allocating any cycle or deduplication nodes.
    auto first=&scope;
    while (first) {
        if (!first->members.empty()) {
            auto it=first->members.lower_bound({owner,{}});
            if (it!=first->members.end() && it->first.owner==owner) break;
        }
        first=first->parent;
    }
    if (!first || walk.ancestors.contains(owner)) return true;
    if (walk.ancestors.size()>8 || prefix.size()>1024) return false;
    walk.ancestors.insert(owner);
    std::set<std::string> seen;
    for (auto frame=first;frame;frame=frame->parent) {
        auto it=frame->members.lower_bound({owner,{}});
        for (;it!=frame->members.end() && it->first.owner==owner;++it) {
            if (!remaining_exports) return false;
            --remaining_exports;
            auto& key=it->first;
            if (!seen.insert(key.path).second) continue;
            auto binding=walk.escaping ? it->second : lookup(scope,key);
            if (binding.value==none && binding.evidence==none) continue;
            // Replacing Body invalidates an older Body.Num even when a
            // declaration in the parent scope still has that dotted key.
            bool replaced=false;
            for (size_t dot=key.path.find('.');dot!=std::string::npos;dot=key.path.find('.',dot+1)) {
                auto parent=lookup(scope,{owner,key.path.substr(0,dot)});
                if (parent.value!=none) { replaced=true; break; }
            }
            if (replaced) continue;
            if (!walk.left) return false;
            --walk.left;
            auto path=prefix+key.path;
            visit(binding,path);
            if (binding.owner!=none && !walk_members(scope,binding.owner,path+".",walk,visit)) return false;
        }
    }
    walk.ancestors.erase(owner);
    return true;
}

// A nested projection gets its own full path without relabeling the
// underlying write, which may also be read from an independent alias.
template<class Emit>
bool snapshot_members(const Scope& scope,Id owner,bool writes_only,Emit emit_member) {
    Walk walk;
    auto save=[&](const Binding& binding,const std::string& path) {
        if (writes_only && binding.value==none) return;
        emit_member(snapshot(binding,path));
    };
    if (walk_members(scope,owner,{},walk,save)) return true;
    gap();
    return false;
}

// Publish the object state at argument and return sites, never at an
// alias declaration where a later overwrite could make it stale.
void export_members(const Scope& scope,Id id) {
    auto owner=owner_of(id);
    auto prior=escape(scope,owner);
    if (prior.argument!=none && prior.cutoff>=std::max(scope.member_cutoff,scope.cutoff))
        method.links.push_back({prior.argument,id,"after-call"});
    else if (prior.cutoff || owner<std::max(scope.member_cutoff,scope.deferred))
        method.values[id].staleMembers=true;
    bool complete=snapshot_members(scope,owner,false,[&](Id value) {
        method.links.push_back({value,id,"member-state"});
    });
    if (!complete) method.values[id].incomplete=true;
}

// Export only writes on the original parameter identity at normal exits.
// Rebinding a parameter to a new object cannot change the caller's object.
void normal_exit(const Scope& scope) {
    ++method.normalExits;
    if (guardHelper) record_guards(scope);
    if (escape(scope,instance).cutoff || scope.member_cutoff) method.receiverEscaped=true;
    if (method.constructor) {
        Walk walk;
        auto save=[&](const Binding& binding,const std::string& path) {
            if (binding.value==none || !instance_field(path)) return;
            auto& value=method.values[binding.value];
            if (value.kind==Kind::member_write && value.path==path)
                method.initializers.push_back(binding.value);
        };
        if (!walk_members(scope,instance,{},walk,save)) gap();
    }
    for (Id owner:written_parameters) {
        if (!remaining_exports) { gap(); break; }
        --remaining_exports;
        snapshot_members(scope,owner,true,[&](Id value) {
            method.exits.push_back({owner,value});
        });
    }
}

// Recognize simple named object and anonymous initializers, preserving
// source order and leaving unsupported collection entries as explicit gaps.
Id initialize(Scope& scope,Index token,Index open,Index end,unsigned depth) {
    auto id=emit(token,Kind::literal,State::nonnull,"new");
    for (Index i=open+1;i<end;) {
        auto limit=u.comma(i,end);
        if (i+2<limit && cs::word(u.at(i)) && u.at(i+1)=="=" && u.at(i+2)!="=") {
            auto input=expression(scope,i+2,limit,depth+1);
            write_member(scope,{id,std::string(u.at(i))},i,input);
        } else if (open==token+1 && path_last(i,limit)==limit-1) {
            auto input=expression(scope,i,limit,depth+1);
            write_member(scope,{id,std::string(u.at(limit-1))},limit-1,input);
        } else unknown(scope,i,limit);
        i=limit+1;
    }
    return id;
}

// Passing o.Body can mutate o.Body.Num without reassigning o.Body.
// Only drop evidence if descendants exist on that receiver.
std::map<Id,Member> member_origins;
bool has_children(const Scope& scope,const Member& key) const {
    Member prefix{key.owner,key.path+"."};
    for (auto frame=&scope;frame;frame=frame->parent) {
        auto it=frame->members.lower_bound(prefix);
        if (it!=frame->members.end() && it->first.owner==key.owner &&
            it->first.path.starts_with(prefix.path)) return true;
    }
    return false;
}

// Passing a parent object exposes any objects stored in its fields. Do
// not hide a parent binding until all its live children have been found.
void escape_owner(Scope& scope,Id owner,Escape change) {
    Walk walk;
    walk.escaping=true;
    std::set<Id> children;
    auto collect=[&](const Binding& binding,const std::string&) {
        if (binding.owner!=none) children.insert(binding.owner);
    };
    if (!walk_members(scope,owner,{},walk,collect)) {
        gap();
        forget_members(scope);
    }
    if (auto origin=live_origin(scope,owner))
        scope.invalidated[origin->owner]={change.cutoff,none};
    for (auto child:children) scope.invalidated[child]={change.cutoff,none};
    scope.invalidated[owner]=change;
}

// Record potential mutations only after all arguments have been evaluated.
// A later member read can then consult the actual callee's exit writes.
void escape_call(Scope& scope,const Invocation& invocation,Index begin,Index name) {
    // A parameterless call can be the first occurrence in a method.
    // Reserve zero for "never escaped" even before emitting its result.
    auto cutoff=std::max<Id>(1,method.values.size());
    for (auto& arg:invocation.args) {
        auto owner=owner_of(arg.value);
        // Both ref and in can mutate an existing reference's members.
        // A by-reference write cannot be used as a definite replacement.
        if (owners.contains(arg.value))
            escape_owner(scope,owner,{cutoff,arg.byReference ? none : arg.value});
        auto origin=member_origins.find(arg.value);
        if (origin!=member_origins.end() && has_children(scope,origin->second))
            forget_members(scope);
    }
    if (u.at(begin-1)=="new") return;
    if (name==begin || u.at(begin)=="this" || field(scope,begin))
        escape_owner(scope,instance,{cutoff,none});
    else if (invocation.receiverVersion!=none) {
        auto receiver=scope.find(u.at(begin));
        auto owner=receiver.owner==none ? receiver.value : receiver.owner;
        // Keep the exact receiver occurrence for a later read of this
        // object's state. A.b.F() does not directly mutate receiver A.
        escape_owner(scope,owner,{cutoff,invocation.receiverValue});
    }
}

// If either side may mutate an owner, do not extend a pre-branch guard
// past the join. Keep differing member definitions as uncertain origins.
void join_members(Scope& outer,const Scope& yes,const Scope& no,Index keyword) {
    outer.member_cutoff=std::max(yes.member_cutoff,no.member_cutoff);
    for (const Scope* arm:{&yes,&no}) {
        for (auto [owner,changed]:arm->invalidated) {
            auto& prior=outer.invalidated[owner];
            prior={std::max(prior.cutoff,changed.cutoff),none};
        }
    }
    auto merge=[&](const Member& key) {
        auto a=lookup(yes,key), b=lookup(no,key);
        if (a.value==b.value) return;
        auto id=emit(keyword,Kind::unknown,State::unknown,"unknown");
        method.values[id].path=key.path;
        for (auto value:{a.value,b.value})
            if (value!=none) method.links.push_back({value,id,"merge"});
        if ((a.value==none || b.value==none) && key.owner<method.values.size() &&
            !escape(outer,key.owner).cutoff)
            method.links.push_back({key.owner,id,"member"});
        outer.members[key]={id,id,State::unknown};
        method.incomplete=true;
    };
    for (auto& [key,_]:yes.members) merge(key);
    for (auto& [key,_]:no.members) if (!yes.members.contains(key)) merge(key);
}
