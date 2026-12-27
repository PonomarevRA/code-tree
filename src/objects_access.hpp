#pragma once
#include "objects_names.hpp"
#include "objects.hpp"

namespace ct::objects {
struct Owner {
    Id id=missing,flags=0;
    String key, display;
};
using Variables=std::unordered_map<View,Receiver>;

// Walk expressions from left to right. The end of a receiver is known before
// its next member, even for nested calls with arguments or chained fields.
class Expressions : public Syntax {
    struct State {
        std::vector<Variables> scopes;
        std::unordered_map<Index,Receiver> results;
        std::unordered_map<Index,View> inferred;

        Receiver* local(View name) {
            for (auto it=scopes.rbegin();it!=scopes.rend();++it)
                if (auto found=it->find(name);found!=it->end()) return &found->second;
            return nullptr;
        }
    };
    std::unordered_map<uint64_t,Id> arities;
    const ScriptArrows& arrows;

    // A tracked assignment must end at an unambiguous expression boundary.
    // A conditional or arithmetic expression cannot borrow its left operand's type.
    void assignment(State& state,Index name,Index start,Index end) {
        auto& variable=state.scopes.back()[at(name)];
        bool constructing=at(start)=="new";
        if (constructing) ++start;
        if (!word(start)) return;
        Index i=start;
        if (constructing) {
            String type=nominal(i,true);
            if (at(i)!="(" || !boundary(next(i),end)) return;
            variable={std::move(type),missing,exact};
            return;
        }
        for (int count=0;count<24;++count) {
            if (!word(i)) return;
            i=angles(i+1);
            if (at(i)=="(") i=next(i);
            if (!dot(i)) break;
            ++i;
        }
        if (i>start+1 && boundary(i,end)) state.inferred[i-1]=at(name);
    }
    bool boundary(Index i,Index end) const { return i==end || at(i)==";"; }
    bool dot(Index i) const { return at(i)=="." || at(i)=="?."; }

    // Install a shadow before visiting the initializer. Empty bindings block
    // fallback to a field of the enclosing class or an imported static name.
    Index variable(State& state,Index i,Index end) {
        String key;
        Index name=i+1;
        if (java) {
            auto before=at(i-1);
            if (before!="{" && before!=";" && before!="(" && before!="}" && before!="final") return i;
            if (at(i)=="return" || at(i)=="throw" || at(i)=="new" || at(i)=="final") return i;
            name=i;
            key=nominal(name);
            while (at(name)=="[") name=next(name);
            if (!word(name)) return i;
            auto separator=at(name+1);
            if (separator!=";" && separator!="=" && separator!=":" && separator!=")") return i;
            if (at(i)=="var") key.clear();
        } else {
            if (at(i)!="const" && at(i)!="let" && at(i)!="var") return i;
            if (!word(name)) return i;
        }
        Index after=name+1;
        bool typed=!java && at(after)==":";
        if (typed) key=nominal(++after);
        charge(key.size()+32);
        state.scopes.back()[at(name)]={key};
        if (!typed && key.empty() && at(after)=="=") assignment(state,name,after+1,end);
        return after-1;
    }

    // Recognize actual assignment operators, not equality tests, comparisons,
    // or the arrow introducing a lambda. Compound assignment reads and writes.
    Id field_use(Index i,Index first) const {
        if (dot(i+1)) return read;
        auto after=at(i+1);
        if (after=="=" && at(i+2)!="=") return write;
        if ((after=="+" || after=="-" || after=="*" || after=="/" || after=="%" ||
             after=="|" || after=="&" || after=="^") && at(i+2)=="=") return read|write;
        if (after=="++" || after=="--" || at(first-1)=="++" || at(first-1)=="--") return read|write;
        if (java && ((after=="+" || after=="-") && at(i+2)==after)) return read|write;
        if (java && ((at(first-1)=="+" || at(first-1)=="-") && at(first-2)==at(first-1))) return read|write;
        return read;
    }

    // For implicit Java names, field lookup precedes a class spelling used
    // for a static receiver. TypeScript never resolves a bare field on this.
    Receiver receiver(State& state,const Owner& owner,Index i,bool is_static) const {
        if (!dot(i-1)) {
            if (!java || owner.id==missing) return {};
            return {owner.key,missing,is_static ? shared : bare};
        }
        Index obj=i-2;
        if (auto prior=state.results.find(obj);prior!=state.results.end()) return prior->second;
        // Prefer a recorded call result to any spelling in its arguments.
        obj=receiver_name(tokens,obj);
        if (!word(obj) || dot(obj-1)) return {};
        if (at(obj)=="this") return {owner.key,missing,is_static ? shared : 0u};
        if (at(obj)=="super") return {owner.key,missing,super};
        if (auto local=state.local(at(obj))) return *local;
        return {qualify(at(obj),true),missing,shared};
    }

    // Nested named functions have a distinct caller. A return annotation may
    // separate the parameters from the opening brace of a TypeScript body.
    Index nested_function(Index i,Index end) const {
        Index name=i+1+(at(i+1)=="*");
        Index open=angles(name+word(name));
        if (at(open)!="(") return i;
        Index body=next(open);
        if (at(body)==":") {
            for (++body;body<end && body-next(open)<512;body=next(body)) {
                if (at(body)==";") return body;
                if (at(body)=="{" && at(body-1)!=":" && at(body-1)!="|" &&
                    at(body-1)!="&" && at(body-1)!="<" && at(body-1)!=",") break;
            }
        }
        return at(body)=="{" ? next(body)-1 : i;
    }

    // An anonymous Java class introduces its own this and local fields. Keep
    // calls in the constructor arguments, then skip the entire class body.
    bool anonymous_class(Index i) const {
        if (!java || at(i-1)!=")") return false;
        auto start=tokens[i-1].mate;
        if (!start || !word(start-1)) return true;
        auto name=at(start-1);
        return name!="if" && name!="while" && name!="for" && name!="catch" &&
               name!="synchronized" && name!="switch" && name!="try";
    }

    // Emit only nominal receiver references and known lexical calls whose
    // return type feeds another expression. No arbitrary token text is cached.
    void expression(State& state,const Owner& owner,Id caller,Index i,bool is_static) {
        auto& token=tokens[i];
        auto known=arities.find(location(token.line,token.column));
        bool call=known!=arities.end();
        Index last=i;
        if (call) {
            auto open=angles(i+1);
            if (at(open)!="(") return;
            last=next(open)-1;
        }
        bool keep=dot(last+1) || state.inferred.contains(last);
        if (at(i-1)=="new") {
            if (keep) state.results[last]={qualify(at(i),true),missing,exact};
            return;
        }
        auto obj=receiver(state,owner,i,is_static);
        bool unknown=obj.key.empty() && obj.previous==missing;
        if (unknown && (!call || !keep)) return;
        if (!call && !dot(i-1) && keep && at(i).front()>='A' && at(i).front()<='Z') return;
        auto mode=call ? invoke : field_use(i,dot(i-1) ? i-2 : i);
        charge(48+obj.key.size()+at(i).size());
        Access fact{caller,owner.id,token.line,token.column,mode,call ? known->second : 0,String(at(i)),obj};
        fact.save(accesses);
        if (keep) state.results[last]={{},access_count,0};
        ++access_count;
    }

protected:
    Expressions(const File& input,const Project& project,Methods* cache,const ScriptArrows& ranges):
        Syntax(input,project,cache),arrows(ranges) {}
    Id access_count=0;

    // Reuse arity and call coordinates from the ordinary language provider.
    void load_calls(View data) {
        Reader reader{data};
        while (!reader.empty()) {
            reader.number();
            auto line=reader.number(),column=reader.number();
            reader.text(); reader.text();
            arities.emplace(location(line,column),reader.number());
        }
    }

    // A method starts a fresh type environment. Nested arrows inherit its
    // lexical this and unshadowed locals, including inferred factory results.
    void body(const Owner& owner,Id caller,Index begin,Index end,Variables params,bool is_static) {
        State state;
        state.scopes.push_back(std::move(params));
        visit(state,owner,caller,begin,end,is_static);
    }

    // Enter only callbacks identified by the lexical pass. Keep half-open
    // ranges and call ownership aligned with the already published references.
    void visit(State& state,const Owner& owner,Id caller,Index begin,Index end,bool is_static) {
        static const Names skip{"return","throw","new","this","super","if","else","for","while",
            "do","switch","case","break","continue","instanceof","try","catch","true","false","null",
            "synchronized","finally","final","assert","yield","class","function","await","typeof"};
        for (Index i=begin;i<end;++i) {
            auto v=at(i);
            if (v=="=>" && !java) {
                auto found=arrows.by_arrow.find(i);
                if (found!=arrows.by_arrow.end()) {
                    const auto& nested=found->second;
                    if (state.scopes.size()>=96 || nested.begin<=i || nested.end>end) throw Invalid{};
                    state.scopes.emplace_back();
                    for (auto name:nested.shadows) state.scopes.back().emplace(name,Receiver{});
                    visit(state,owner,nested.caller,nested.begin,nested.end,is_static);
                    state.scopes.pop_back();
                    i=at(i+1)=="{" ? nested.end : nested.end-1;
                    continue;
                }
            }
            if (v=="{") {
                if (at(i-1)=="=>" || at(i-1)=="->" || anonymous_class(i)) { i=next(i)-1; continue; }
                if (state.scopes.size()>=96) throw Invalid{};
                state.scopes.emplace_back();
            }
            if (v=="}" && state.scopes.size()>1) state.scopes.pop_back();
            if (v=="class" && !dot(i-1) && word(i+1)) {
                while (i<end && at(i)!="{" && at(i)!=";") i=next(i);
                i=next(i)-1;
                continue;
            }
            if (v=="function" && !dot(i-1)) {
                i=nested_function(i,end);
                continue;
            }
            if (word(i) && (dot(i-1) || !skip.contains(v))) {
                if (!dot(i-1)) {
                    auto name=variable(state,i,end);
                    if (name!=i) { i=name; continue; }
                    if (auto local=state.local(v)) {
                        if (at(i+1)=="=" && at(i+2)!="=") *local={};
                        continue;
                    }
                }
                expression(state,owner,caller,i,is_static);
            }
            auto found=state.inferred.find(i);
            if (found==state.inferred.end()) continue;
            auto value=state.results.find(i);
            if (value==state.results.end()) continue;
            if (auto local=state.local(found->second)) *local=value->second;
        }
    }
};
}
