#include "profile_scan.hpp"
#include "lisp.hpp"
#include "infer_rules.hpp"
#include "profile/scope.hpp"
#include "profile/first_argument.hpp"
#include <map>

namespace ct::profile {
namespace {
using namespace ct::infer;

// Aggregate duplicate syntax before serializing. Large repeated names can
// amplify a small source into many records, so bound emitted data separately.
class Observations {
    size_t remaining=32u<<20;
    std::map<std::pair<String,String>,size_t> index;

public:
    Evidence data;

    // Charge loop-independent overhead as well as repeated token strings.
    void reserve(size_t bytes) {
        if (bytes>remaining) throw Invalid{};
        remaining-=bytes;
    }

    // An observed but untyped receiver is a counterexample to type coverage.
    void count(View kind,View pattern,bool supported=true) {
        auto [it,inserted]=index.try_emplace({String(kind),String(pattern)},data.rules.size());
        if (inserted) {
            reserve(256+2*pattern.size());
            data.rules.push_back({String(kind),String(pattern)});
        }
        auto& rule=data.rules[it->second];
        if (supported) ++rule.support;
        else ++rule.conflicts;
    }
};

struct Body {
    Id begin,end;
    View shape;
};

// This pass reuses the native lexer's coordinates, delimiters, argument
// counting and work budget. A weak pattern is recorded even on first sight.
class Scanner final : private Rules {
    Observations out;
    detail::Scopes scope;
    detail::FirstArgument firstArgument;
    Names explicitNames;
    Id deferred=missing;

    // Explicit begin/end pairs can nest on a single line. Reuse the mate
    // field for begin tokens, never the existing bracket pairs.
    void delimiters() {
        std::vector<Id> pending;
        for (Id i=0;i<size;++i) {
            if (!word(i) || qualified(i)) continue;
            // Collect typed declarations before lookup, including forward calls.
            if (at(i-1)=="fn" && control(at(i)) && explicit_name(i))
                explicitNames.insert(at(i));
            if (at(i)=="begin") pending.push_back(i);
            else if (at(i)=="end" && !pending.empty()) {
                tokens[pending.back()].mate=i;
                pending.pop_back();
            }
        }
    }

    // Match a body without consuming a later sibling as its first statement.
    bool body(Id start,Id indent,bool expression,Body& result) {
        if (start>=size) return false;
        if (at(start)=="{" || at(start)=="begin") {
            if (tokens[start].mate==missing) throw Invalid{};
            result={start+1,tokens[start].mate,at(start)=="{" ? "brace" : "begin-end"};
            return true;
        }
        bool expr=expression && (at(start)=="=" || at(start)=="=>");
        if (at(start)==":" || expr) ++start;
        if (start>=size) return false;
        bool multi=head(start);
        if (multi && tokens[start].pos.column<=indent) return false;
        if (!multi && !expr) return false;
        Id end=body_end(start,indent,multi);
        result={start,end,expr ? "expression" : "indent"};
        return start<end;
    }

    // Only a named type with a real body may supply a static receiver.
    bool type_body(Id& i) {
        if (at(i)!="class" && at(i)!="struct" && at(i)!="object" && at(i)!="record") return false;
        Body block{};
        if (!word(i+1) || head(i+1) || !body(i+2,tokens[i].pos.column,false,block)) return false;
        // A local or nested class needs an owner path, which the profile
        // does not encode. Hide the spelling and skip its member declarations.
        if (scope.caller()!=missing || !scope.owner().empty()) {
            scope.bind(at(i+1),{});
            i=block.end;
            return true;
        }
        scope.bind(at(i+1),at(i+1));
        out.count("type","declared class");
        out.count("block",block.shape);
        scope.enter(block.end,missing,at(i+1));
        i=block.begin;
        return true;
    }

    // A single identifier or its generic instantiation is sufficient. Reject
    // qualified, optional and union types rather than guessing one constituent.
    View simple_type(Id i,Id end) const {
        if (at(i)=="*" || at(i)=="&" || at(i)=="var" || at(i)=="mut") ++i;
        if (at(i)=="const") ++i;
        if (i>=end || !word(i)) return {};
        Id after=i+1;
        if (at(after)=="<") after=after_angles(after);
        if (after==missing || after>end) return {};
        if (after==end || head(after) || at(after)=="=" || at(after)==";") return at(i);
        return {};
    }

    // Bind ordinary, annotated and type-first parameter names. Untyped
    // parameters still block a call to a like-named function or class.
    View parameter(Id i,Id end) {
        if (i>=end || !word(i)) return {};
        View type;
        if (at(i+1)==":") {
            type=simple_type(i+2,end);
            out.count("type","name: Type",!type.empty());
        } else if (word(i+1) && (i+2==end || at(i+2)=="=")) {
            type=at(i);
            ++i;
            out.count("type","Type name");
        } else if (at(i)=="self" || at(i)=="this") type=scope.owner();
        scope.bind(at(i),type);
        return type;
    }

    // Walk argument boundaries once, keeping generic type commas opaque.
    View parameters(Id open) {
        View first;
        Id start=open+1,end=tokens[open].mate;
        for (Id j=start;j<end;j=next_item(j,true)) {
            spend();
            if (at(j)!="," && at(j)!=";") continue;
            auto type=parameter(start,j);
            if (start==open+1) first=type;
            start=j+1;
        }
        auto last=parameter(start,end);
        return start==open+1 ? last : first;
    }

    // Declare ownership by lexical parent coordinates; a repeated name
    // alone cannot identify the caller or the containing function.
    void declare(Id name,Id open,View intro,const Body& block,View receiver={},View type={}) {
        auto pos=tokens[name].pos;
        auto owner=type.empty() ? scope.owner() : type;
        String pattern=String(intro);
        if (!receiver.empty()) pattern+=" (receiver)";
        pattern+=" (...) "+String(block.shape);
        bool strong=!block.shape.starts_with("pair ") &&
                    (marker(intro) || (!owner.empty() && intro=="static"));
        Declaration decl{String(at(name)),String(owner),pattern,pos.line,pos.column,
                         comma_count(open,true),!strong};
        if (scope.caller()!=missing) {
            const auto& parent=out.data.declarations[scope.caller()];
            out.count("nesting",parent.rule+" > "+pattern);
            decl.parentLine=parent.line;
            decl.parentColumn=parent.column;
        }
        out.reserve(256+owner.size()+pattern.size()+at(name).size());
        out.count("declaration",pattern);
        out.count("block",block.shape);
        scope.enter(block.end,Id(out.data.declarations.size()),owner);
        out.data.declarations.push_back(std::move(decl));
        if (!receiver.empty()) {
            scope.bind(receiver,type);
            out.count("type","explicit receiver");
        }
        auto first=parameters(open);
        const auto& d=out.data.declarations.back();
        if (d.parentLine) return;
        if (!owner.empty()) firstArgument.member(owner,at(name));
        else if (d.arity) {
            // Ordinary value parameters alone give too little evidence that
            // a free function can also be called through a receiver.
            auto qualifier=at(open+3);
            bool indirect=at(open+2)==":" && (qualifier=="*" || qualifier=="&" ||
                                              qualifier=="var" || qualifier=="mut");
            firstArgument.observe(at(name),d.arity,indirect && !d.weak ? first : View{});
        }
    }

    // A separate receiver group appears before the method name in Go and V.
    // The body and parameter group must both be present. Never attach an
    // arbitrary qualified call to an inferred method by name alone.
    bool receiver_header(Id& i) {
        if (scope.caller()!=missing || !marker(at(i)) || at(i+1)!="(") return false;
        Id close=tokens[i+1].mate;
        Id first=i+2;
        if (at(first)=="mut") ++first;
        if (first>=close || !word(first)) return false;
        Id type=first+1;
        if (at(type)=="*") ++type;
        if (type+1!=close || !word(type) || !word(close+1)) return false;
        Id name=close+1,open=arguments(name);
        if (open==missing || head(name) || head(open)) return false;
        Id start=next(open);
        if (at(start)=="(") start=next(start);
        else start=after_type(start);
        if (at(start)!="{") return false;
        Body block{start+1,tokens[start].mate,"brace"};
        declare(name,open,at(i),block,at(first),at(type));
        i=block.begin;
        return true;
    }

    // Infer an unknown delimiter pair from layout, without a language or
    // keyword list. A lone marker at the original indentation must follow a
    // nonempty indented body. Aggregate exact pairs across the suffix group.
    bool discover_pair(Id& i,Id name,Id open,Id start,View intro) {
        if (name!=i+1 || scope.caller()!=missing || !head(i) || !word(start) ||
            head(start) || !head(start+1) || start+1>=size || control(at(start))) return false;
        Id indent=tokens[i].pos.column;
        if (tokens[start+1].pos.column<=indent) return false;
        Id stop=start+1;
        while (stop<scope.end() && (!head(stop) || tokens[stop].pos.column>indent)) {
            spend();
            stop=next(stop);
        }
        if (stop>=scope.end() || tokens[stop].pos.column!=indent || !word(stop) ||
            (stop+1<size && !head(stop+1)) || control(at(stop)) || at(stop)==at(start)) return false;
        auto pattern="pair "+String(at(start))+" "+String(at(stop));
        declare(name,open,intro,{start+1,stop,pattern});
        i=start+1;
        return true;
    }

    // Mine unrecognized separators after a top-level signature. Generalize
    // names and arguments but retain the introducer and short operator run.
    // This evidence never establishes a scope, declaration or call.
    void candidate(Id first,Id name,Id separator,View intro) {
        if (name==first || !head(first) || scope.caller()!=missing || !scope.owner().empty() ||
            intro.size()>48 || separator>=size || head(separator)) return;
        Id end=separator;
        String shape;
        constexpr View operators="~!%^&*+-=/|<>?:@";
        while (end<size && !head(end) && !at(end).empty() &&
               at(end).find_first_not_of(operators)==View::npos) {
            shape+=at(end++);
            if (shape.size()>6) return;
        }
        // A keyword label can also separate the signature and inline body.
        // Normalize it to avoid storing body identifiers in the vocabulary.
        if (at(separator)=="," && word(separator+1) && at(separator+2)==":" &&
            !head(separator+1) && !head(separator+2)) {
            shape=", word:";
            end=separator+3;
        }
        if (shape.empty() || end>=size || head(end) || at(end)==";" || at(end)=="}") return;
        out.count("candidate",String(intro)+" (...) "+shape+" expression");
    }

    // Recognize a structural header at a statement boundary, including an
    // unfamiliar introducer. A receiver call or control header is excluded.
    bool header(Id& i) {
        if (type_body(i) || receiver_header(i)) return true;
        if (control(at(i))) return false;
        Id name=i;
        while (name-i<4 && word(name+1) && !head(name+1)) {
            if (at(name)!="public" && at(name)!="pub" && at(name)!="private" && at(name)!="export" &&
                at(name)!="static" && at(name)!="async") break;
            ++name;
        }
        if (word(name+1) && !head(name+1)) ++name;
        if ((control(at(name)) && !explicit_name(name)) || marker(at(name))) return false;
        if (name==i && scope.caller()!=missing) return false;
        Id open=arguments(name);
        if (open==missing || head(open)) return false;
        Id start=next(open);
        if (start<size && tokens[start].arm) return false;
        // Share the return-type grammar with strict inference. Require a
        // following brace to distinguish a type from the first statement.
        Id tail=after_type(start);
        bool suffix=tail!=start && at(tail)=="{" && !head(start) &&
                    (name!=i || !scope.owner().empty());
        if (suffix) {
            start=tail;
            out.count("type","result before brace");
        }
        bool annotated=(at(start)==":" || at(start)=="->") && word(start+1) && !head(start+1);
        if (annotated) {
            start+=2;
            if (at(start)=="<") start=after_angles(start);
        }
        View intro=name==i ? "name" : at(name-1);
        // A prototype has no observed body. Count it once for its header,
        // allowing the group to apply it to each matching body convention.
        if (at(start)==";" && name!=i && !marker(intro) && intro!="static") {
            out.count("prototype",String(intro)+" (...)",false);
            i=start+1;
            return true;
        }
        Body block{};
        if (!body(start,tokens[i].pos.column,true,block)) {
            if (discover_pair(i,name,open,start,intro)) return true;
            if (!annotated) candidate(i,name,start,intro);
            return false;
        }
        if (annotated) out.count("type","return annotation");
        declare(name,open,intro,block);
        i=block.begin;
        return true;
    }

    // A control line may introduce a smaller indented region inside an
    // indented function. A brace or explicit pair supplies its own boundary.
    void control_block(Id i) {
        static const Names controls{"if","else","elif","while","for","foreach","try","catch","finally"};
        if (!head(i) || !controls.contains(at(i))) return;
        Id j=i+1;
        while (j<scope.end() && !head(j)) {
            spend();
            if (at(j)=="{" || at(j)=="begin" || at(j)==";") return;
            j=next(j);
        }
        if (j>=scope.end() || at(j)=="{" || at(j)=="begin") return;
        Id indent=tokens[i].pos.column;
        if (tokens[j].pos.column<=indent) return;
        auto end=std::min(scope.end(),body_end(j,indent,true));
        scope.enter(end,scope.caller(),scope.owner());
    }

    // Local declarations hide outer receivers through the end of the
    // current block. Reassignments discard conflicting type information.
    void variable(Id i) {
        auto prefix=at(i);
        bool local=prefix=="let" || prefix=="var" || prefix=="val" ||
                   prefix=="const" || prefix=="local";
        if (local) ++i;
        if (!word(i) || control(at(i))) return;
        Id k=i+1;
        View type;
        if (!local && word(k) && !head(k) && (at(k+1)=="=" || at(k+1)==";")) {
            type=at(i);
            ++i;
            ++k;
            local=true;
            out.count("type","Type name");
        } else if (at(k)==":") {
            local=true;
            type=simple_type(k+1,scope.end());
            out.count("type","name: Type",!type.empty());
            k+=2;
        }
        bool assignment=at(k)=="=" || at(k)==":=";
        if (!local && !assignment) return;
        if (assignment && at(k+1)=="new" && word(k+2) && arguments(k+2)!=missing) {
            auto created=at(k+2);
            out.count("type","new Type(...)");
            if (type.empty() || type==created) type=created;
            else type={};
        }
        if (local && same_initializer(i) && out.data.declarations[scope.caller()].rule.starts_with("fn ("))
            deferred=i+3;
        else if (local) scope.bind(at(i),type);
        else scope.assign(at(i),type);
    }

    // Resolve simple lexical receivers. Never treat a chain suffix or
    // arbitrary capitalized identifier as the name of a declared class.
    View receiver_type(View receiver) {
        if (auto value=scope.find(receiver)) return *value;
        if (receiver=="self" || receiver=="this") return scope.owner();
        return {};
    }

    // Accept an unparenthesized call only as an entire return expression.
    // Require one or more simple comma-separated arguments on the same line.
    Id bare_arity(Id i) {
        if (at(i-1)!="return" || head(i) || qualified(i-1)) return missing;
        Id j=i+1;
        for (Id count=1;count<=16;++count) {
            spend();
            if (j>=scope.end() || head(j)) return missing;
            auto s=at(j++);
            if (word(j-1)) {
                if (control(s) || marker(s)) return missing;
            } else if (!s.empty() && !digit(s.front())) return missing;
            if (j==scope.end() || head(j) || at(j)==";") return count;
            if (at(j)!=",") return missing;
            ++j;
        }
        return missing;
    }

    // Record unresolved receiver sites as observations, with no inferred
    // type. Target ranking and scope checks are performed on the full group.
    void call(Id i) {
        if (marker(at(i)) || at(i-1)=="new") return;
        if (control(at(i)) && !explicitNames.contains(at(i))) return;
        Id open=invocation(i);
        if (open!=missing && tokens[open].mate>=scope.end()) return;
        bool pipe=piped(i);
        if (open==missing && !pipe && at(i-1)!="return") return;
        View receiver,type;
        if (member_access(i)) {
            if (open==missing || !word(i-2) || qualified(i-2)) return;
            receiver=at(i-2);
            type=receiver_type(receiver);
            out.count("type","receiver type",!type.empty());
        } else if (qualified(i) || scope.find(at(i))) return;
        Id arity=pipe ? pipe_arity(i,open,scope.end()) :
                 open==missing ? bare_arity(i) : comma_count(open);
        if (arity==missing) return;
        auto pos=tokens[i].pos;
        const auto& caller=out.data.declarations[scope.caller()];
        auto style=receiver.empty() ? "name(...)" : "receiver(...)";
        if (pipe) style="pipeline";
        else if (open==missing) style="name args";
        out.reserve(256+caller.name.size()+at(i).size()+receiver.size()+type.size());
        if (at(i-1)=="." && !type.empty() && receiver!=type)
            firstArgument.candidate(Id(out.data.calls.size()));
        out.data.calls.push_back({caller.name,String(at(i)),String(receiver),String(type),style,
                                  pos.line,pos.column,arity,caller.line,caller.column});
    }

public:
    explicit Scanner(View text):Rules(text),scope(size) {}

    // Consume each header once. Process nested blocks and calls in source
    // order so declarations cannot change the meaning of an earlier use.
    Evidence run() {
        if (markup()) return {};
        delimiters();
        for (Id i=0;i<size;) {
            scope.advance(i);
            if (i==deferred) {
                scope.bind(at(i-1),{});
                deferred=missing;
            }
            if (at(i)=="{" || (at(i)=="begin" && tokens[i].mate!=missing)) {
                scope.enter(tokens[i].mate,scope.caller(),scope.owner());
            } else if (word(i)) {
                if (boundary(i) || at(i-1)=="begin" || at(i-1)=="end") {
                    if (header(i)) continue;
                    if (scope.caller()!=missing) {
                        control_block(i);
                        variable(i);
                    }
                }
                if (scope.caller()!=missing) call(i);
            }
            ++i;
        }
        firstArgument.classify(out.data.calls);
        for (const auto& call:out.data.calls) out.count("call",call.style);
        return std::move(out.data);
    }
};
}

// Malformed delimiters and exhausted budgets cannot publish partial evidence.
Evidence scan(const File& file) {
    if (lisp::candidate(file.text)) return lisp::observations(file);
    try { return Scanner(file.text).run(); }
    catch (const symbols::Invalid&) { return {}; }
}
}
