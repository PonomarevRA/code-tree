// A throwing fallback cannot supply a value or mutate the surviving arm.
// Keep its calls conditional and preserve the check's incoming evidence.
Id guarded_value(Scope& scope,Index first,Index last,Index end,unsigned depth) {
    Test test{first,true,none,last};
    check_operand(scope,test);
    bool before=partial_path;
    Scope failure{&scope};
    failure.conditional=true;
    expression(failure,last+4,end,depth+1);
    partial_path=before;
    bool local=test.member.path.empty();
    if (local ? scope.find(u.at(first)).value==none : test.member.owner==none)
        return test.evidence;
    refine(scope,test,true);
    if (local) return read(scope,first);
    return read_member(scope,first,last,access(scope,first,last),Kind::member_read);
}

// A numeric predicate reads its local but cannot establish a null guard.
// Keep calls, assignments and comparison chains on the opaque path.
Index numeric_test(Index begin,Index end) const {
    while (begin<end && u.at(begin)=="(" && u.next(begin)==end) { ++begin; --end; }
    if (begin+3>end || !cs::word(u.at(begin)) || !u.at(end-1).starts_with('0')) return cs::none;
    auto op=u.at(begin+1);
    if (op=="<" || op==">") {
        if (begin+3==end) return begin;
    } else if (op!="!" && op!="=") return cs::none;
    if (begin+4==end && u.at(begin+2)=="=") return begin;
    return cs::none;
}

// Validate all operands before committing a short-circuit test. A homogeneous
// && chain only proves its true arm. A || chain only proves its false arm.
// Calls, writes, mixed operators and unbound names take the opaque path.
bool compound_tests(Scope& scope,Scope& yes,Scope& no,Index start,Index end) {
    auto split=u.stop(start,end,{"&","|"});
    if (split==end || split+1>=end || u.at(split)!=u.at(split+1)) return false;
    auto op=u.at(split);
    std::vector<Test> tests;
    for (auto i=start;i<end;) {
        auto limit=u.stop(i,end,{"&","|"});
        if (limit<end && (limit+2>=end || u.at(limit)!=op || u.at(limit+1)!=op)) return false;
        auto test=null_test(i,limit);
        if (test.token==cs::none) {
            auto flag=operand(i+(u.at(i)=="!"),limit);
            if (flag==cs::none) flag=numeric_test(i,limit);
            if (flag==cs::none || scope.find(u.at(flag)).value==none) return false;
            test.last=flag;
        } else if (test.last!=test.token || scope.find(u.at(test.token)).value==none) return false;
        tests.push_back(test);
        i=limit+2;
    }
    auto& arm=op=="&" ? yes : no;
    for (auto& test:tests) {
        if (test.token==cs::none) read(arm,test.last);
        else {
            check_operand(arm,test);
            refine(arm,test,op=="&");
        }
    }
    return true;
}
