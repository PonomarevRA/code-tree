// Included inside Flow. Validate the whole selector before emitting facts.
// A lambda return belongs to the delegate, never to the enclosing method.
struct Selector {
    Index first=cs::none, second=cs::none, arrow=cs::none;
    Index statements=cs::none, body=cs::none, end=cs::none;
};

// Both inferred parameters and explicit types use the ordinary local type grammar.
Index lambda_parameter(Index i,Index end) const {
    if (i>=end || !cs::word(u.at(end-1))) return cs::none;
    return i+1==end || local(i,end-1) ? end-1 : cs::none;
}

// Accept straight-line blocks only. Do not run the general statement walker
// here because it also exports method exits and reachable return values.
bool lambda_block(Selector& result,Index open,Index close) const {
    static const cs::Names control{"if","else","for","foreach","while","do","switch","goto",
        "try","catch","finally","throw","using","lock","fixed","yield","unsafe","ref","{"};
    result.statements=open+1;
    for (auto i=open+1;i<close;) {
        if (control.contains(u.at(i)) || u.locals.contains(i)) return false;
        auto semi=u.stop(i,close,{";"});
        if (semi==close) return false;
        if (u.at(i)=="return") {
            if (semi+1!=close || i+1==semi) return false;
            result.body=i+1;
            result.end=semi;
            return true;
        }
        i=semi+1;
    }
    return false;
}

// Recognize up to two parameters. The operator decides whether the second
// parameter is an index, another sequence's item or an opaque callback input.
Selector selector(Index i,Index end) const {
    if (u.at(i)=="static") ++i;
    if (u.at(i)=="async" && u.at(i+1)!="=>") ++i;
    if (i>=end) return {};
    auto arrow=u.next(i);
    if (arrow+1>=end || u.at(arrow)!="=>") return {};
    Selector result;
    result.arrow=arrow;
    if (u.at(i)=="(") {
        auto close=arrow-1;
        auto comma=u.comma(i+1,close);
        if (i+1!=close) {
            result.first=lambda_parameter(i+1,comma);
            if (result.first==cs::none) return {};
        }
        if (comma!=close) {
            if (u.comma(comma+1,close)!=close) return {};
            result.second=lambda_parameter(comma+1,close);
            if (result.second==cs::none || u.at(result.first)==u.at(result.second)) return {};
        }
    } else {
        result.first=lambda_parameter(i,arrow);
        if (result.first==cs::none) return {};
    }
    if (u.at(arrow+1)=="{") {
        if (u.next(arrow+1)!=end || !lambda_block(result,arrow+1,end-1)) return {};
    } else {
        result.body=arrow+1;
        result.end=end;
    }
    return result;
}

// A selector parameter is a new binding even for an untraceable input.
// A numeric index or arbitrary callback argument must not alias an element.
void bind_parameter(Scope& local,Index name,Id source) {
    if (name==cs::none) return;
    auto id=source==none ? emit(name,Kind::lambda,State::unknown)
                         : pipeline_step(name,source,"element",Kind::lambda);
    local.changes[u.at(name)]={id,id};
}

// Use one deferred boundary for every parameter and local in the lambda.
// Reads of captures keep their origin, but cannot rely on an earlier guard.
void bind_selector(Scope& local,const Selector& lambda,unsigned depth,Id first,Id second=none) {
    local.deferred=method.values.size();
    local.conditional=true;
    bind_parameter(local,lambda.first,first);
    bind_parameter(local,lambda.second,second);
    for (auto i=lambda.statements;i<lambda.body-1;) {
        auto semi=u.stop(i,lambda.body-1,{";"});
        simple(local,i,semi,depth+1);
        i=semi+1;
    }
}

// A callback passed to an arbitrary API has no known input contract. Record
// reads and possible mutations in its body without returning its payload as
// the delegate reference or making it a return of the outer method.
Id callback(Scope& scope,const Selector& lambda,unsigned depth) {
    Scope local{&scope};
    bind_selector(local,lambda,depth,none);
    expression(local,lambda.body,lambda.end,depth+1);
    delegate_effects(scope,local);
    return emit(lambda.arrow,Kind::lambda,State::unknown);
}
