#include "facts.hpp"
#include "../csharp_index.hpp"
#include <set>

namespace ct::trace {
namespace {
using cs::Index;
using cs::View;

// An overlay contains only changes in this block. A branch must not copy
// every live local, and its own declarations must not escape at the join.
struct Binding {
    Id declaration=none, value=none;
    State state=State::inherit;
    Pos guard{};
    // Separate from the write ID so a guard can be followed forwards
    // without becoming a different reaching definition at a join.
    Id evidence=none;
    Id owner=none; // Direct copies of a receiver share its member versions.
    Id priorArgument=none; // A stand-alone call on this exact local version.
};
struct Member {
    Id owner=none;
    std::string path{};
    auto operator<=>(const Member&) const = default;
};
struct Escape {
    Id cutoff=0,argument=none;
};
using Changes=std::map<View,Binding>;
struct Scope {
    const Scope* parent=nullptr;
    Changes changes{};
    // Values are appended in evaluation order. An opaque operation can
    // invalidate every visible version without iterating over all locals.
    Id cutoff=parent ? parent->cutoff : 0;

    bool conditional=parent && parent->conditional;
    std::map<Member,Binding> members{};
    std::map<Id,Escape> invalidated{};
    Id deferred=parent ? parent->deferred : 0;
    Id member_cutoff=parent ? parent->member_cutoff : 0;

    // Walk at most the parser's nesting limit to find the closest declaration.
    Binding find(View name) const {
        for (auto frame=this;frame;frame=frame->parent) {
            auto it=frame->changes.find(name);
            if (it==frame->changes.end()) continue;
            auto binding=it->second;
            if (binding.value<cutoff) return {binding.declaration,none,State::unknown};
            if (binding.value<deferred)
                return {binding.declaration,binding.value,State::unknown,{},none,binding.owner};
            return binding;
        }
        return {};
    }

    // Discard block locals, including any that hid an outer name.
    void commit(const Scope& child) {
        cutoff=child.cutoff;
        member_cutoff=child.member_cutoff;
        for (auto& [key,binding]:child.members) members[key]=binding;
        for (auto [owner,limit]:child.invalidated) invalidated[owner]=limit;
        for (auto [name,binding]:child.changes)
            if (find(name).declaration==binding.declaration) changes[name]=binding;
    }
};

struct Test {
    Index token=cs::none;
    bool positive=false;
    Id evidence=none;
    Index last=cs::none;
    Member member{};
};
struct Unsupported {};

// These names must be known before walking the first method. A local
// function may be called before its declaration, including after a return.
struct Helpers {
    cs::Names captures,callable_names;
    bool has_nameof=false;

    explicit Helpers(const cs::Unit& unit) {
        for (auto& method:unit.methods) {
            callable_names.insert(method.name);
            if (method.parent!=cs::none && !method.is_static) captures.insert(method.name);
            if (method.name=="nameof") has_nameof=true;
        }
    }
};

// Only identifiers and fixed labels cross the source lifetime boundary.
// Token coordinates and the spelling of escaped names follow the C# graph.
class Flow {
    const cs::Unit& u;
    const cs::Method& declaration;
    const Helpers& helpers;
    const cs::Interpolations& holes;
    const std::vector<Pos>& resolvedHelpers;
    Method method;
    // The method flag covers every path. A backwards query needs only
    // the prefix that can reach the occurrence under consideration.
    bool partial_path=false;

    // Record a gap that may change the remaining flow on this path.
    void gap() {
        method.incomplete=true;
        partial_path=true;
    }

    // Capturing calls and interpolation holes may assign any live local.
    // Never connect a later read to a guard from before such an operation.
    void forget(Scope& scope) {
        gap();
        scope.cutoff=method.values.size();
    }

    // Lexer keeps only the opening quote. The source prefix still tells us
    // whether the skipped string may contain executable interpolation holes.
    bool interpolated(Index i) const {
        auto token=u.at(i);
        if (token!="\"") return false;
        auto start=token.data();
        auto base=u.file.text.data();
        if (start!=base && start[-1]=='@') --start;
        return start!=base && start[-1]=='$';
    }

    Pos pos(Index i) const { return {u.tokens[i].line,u.tokens[i].column}; }

    // Count UTF-16 code units, matching the graph lexer for non-BMP names.
    Id width(View spelling) const {
        // Lexer removes the optional @ on non-keywords but leaves the
        // physical start column unchanged. Identifier views borrow the file.
        Id units=0;
        if (cs::word(spelling) && !spelling.starts_with('@') &&
            spelling.data()!=u.file.text.data() && spelling.data()[-1]=='@') ++units;
        for (unsigned char c:spelling)
            if ((c&0xc0)!=0x80) units+=c>=0xf0 ? 2 : 1;
        return units;
    }

    // Fixed labels for anonymous expressions never include literal contents.
    Id emit(const cs::Token& site,Kind kind,State state,View label={},Pos guard={}) {
        auto token=site.text;
        if (token.empty()) throw Unsupported{};
        if (label.empty()) label=token;
        Id id=method.values.size();
        method.values.push_back({{site.line,site.column},std::string(label),kind,state,width(token),guard});
        method.values.back().incomplete=partial_path || state==State::unknown;
        return id;
    }

    Id emit(Index i,Kind kind,State state=State::inherit,View label={},Pos guard={}) {
        if (i>=u.tokens.size()) throw Unsupported{};
        return emit(u.tokens[i],kind,state,label,guard);
    }

    #include "members.inc"

    bool guardHelper=false;

    // Only synchronous, non-dispatched void methods can certify their
    // arguments at the point the caller resumes after an ordinary call.
    bool guard_helper(Index name) const {
        if (declaration.constructor || declaration.parent!=cs::none || u.at(name-1)!="void") return false;
        if (declaration.slot_flags & (cs::virtual_slot|cs::override_slot|cs::abstract_slot)) return false;
        for (auto i=name-1;i && name-i<64;) {
            auto token=u.at(--i);
            // Attributes may suppress the call entirely (Conditional).
            if (token=="async" || token=="extern" || token=="partial" || token=="]") return false;
            if (token=="{" || token=="}" || token==";") return true;
        }
        return false;
    }

    // Intersect the proven original parameter versions across all normal
    // exits. A null-returning branch is not a throwing guard.
    void record_guards(const Scope& scope) {
        if (method.normalExits==1) method.ensures=method.parameters;
        if (method.ensures.size()>remaining_exports) {
            method.ensures.clear();
            return;
        }
        remaining_exports-=method.ensures.size();
        std::erase_if(method.ensures,[&](Id id) {
            const auto& parameter=declaration.parameters[id];
            auto binding=scope.find(parameter.name);
            return parameter.passing || binding.value!=id || binding.state!=State::guarded;
        });
    }

    // Reuse the declaration parser's split, including attributes and defaults.
    // A primary constructor's anchor is already the opening parenthesis.
    void parameters() {
        const auto& params=declaration.parameters;
        if (params.empty()) return;
        method.extension=params.front().extension;
        method.variadic=params.back().variadic;
        if (method.variadic && params.back().type.ends_with("[]"))
            method.arrayType=params.back().type;
        auto first=std::lower_bound(u.tokens.begin(),u.tokens.end(),method.pos,
            [](const cs::Token& t,Pos p){return t.line<p.line || (t.line==p.line && t.column<p.column);});
        Index open=first-u.tokens.begin();
        guardHelper=guard_helper(open);
        bool primary=method.constructor && u.at(open)=="(";
        if (!primary) open=u.angles(open+1,declaration.begin);
        if (u.at(open)!="(") throw Unsupported{};
        Index end=u.tokens[open].mate;
        Index i=open+1;
        std::vector<Index> captures;
        for (const auto& param:params) {
            auto next=u.comma(i,end);
            auto eq=u.stop(i,next,{"="});
            if (eq<=i || u.at(eq-1)!=param.name || !cs::word(param.name)) throw Unsupported{};
            State state=param.passing==3 ? State::unknown : State::inherit;
            auto id=emit(eq-1,Kind::parameter,state);
            method.values[id].http=http_parameter(i,eq);
            method.parameters.push_back(id);
            if (primary) captures.push_back(eq-1);
            i=next+1;
        }
        // Keep the contiguous parameter IDs and their cursor precedence.
        if (primary) primary_writes(open,captures);
    }

    // Reads of a check consume the incoming version. Only subsequent reads
    // on the corresponding path can carry this check as guard evidence.
    Id read(const Scope& scope,const cs::Token& site,Kind kind=Kind::read) {
        auto binding=scope.find(site.text);
        if (binding.value==none) {
            method.incomplete=true;
            return emit(site,kind,State::unknown);
        }
        auto id=emit(site,kind,binding.state,{},binding.guard);
        method.values[id].priorArgument=binding.priorArgument;
        if (kind==Kind::read) owners[id]=binding.owner==none ? binding.value : binding.owner;
        auto input=binding.evidence==none ? binding.value : binding.evidence;
        method.values[id].incomplete |= method.values[input].incomplete;
        method.links.push_back({input,id,kind==Kind::check ? "check" : "read"});
        return id;
    }

    Id read(const Scope& scope,Index i,Kind kind=Kind::read) {
        return read(scope,u.tokens.at(i),kind);
    }

    // Accept a single identifier or dotted path, retaining only the local
    // receiver. An assignment or call in a hole may replace any binding.
    Id interpolation(Scope& scope,Index i) {
        method.incomplete=true;
        auto result=emit(i,Kind::unknown,State::unknown,"interpolation");
        auto found=holes.find(i);
        if (found==holes.end()) return result;
        for (const auto& hole:found->second) {
            auto root=field_root(hole);
            if (root.text.empty()) {
                forget(scope);
                break;
            }
            if (scope.find(root.text).declaration==none) continue;
            auto input=read(scope,root);
            method.links.push_back({input,result,"interpolate"});
        }
        return result;
    }

    // Use the graph lexer's UTF-16 positions and escaped identifier rules.
    // Only lex simple paths here. Complex holes may contain directives,
    // comments or nested literals which must remain opaque to this pass.
    static cs::Token field_root(const cs::Token& hole) {
        for (unsigned char c:hole.text)
            if (!cs::part(c) && c!='@' && c!='.' && c!=' ' && c!='\t') return {};
        auto path=cs::Lexer(hole.text,{},hole.line,hole.column).run();
        if (path.size()%2==0) return {};
        for (size_t i=0;i<path.size();++i) {
            if (i%2==0 && !cs::word(path[i].text)) return {};
            if (i%2==1 && path[i].text!=".") return {};
        }
        return path.front();
    }

    // Break a version on an unmodelled write, including ref/out calls.
    void invalidate(Scope& scope,Index i) {
        method.incomplete=true;
        if (u.at(i-1)=="." || field(scope,i)) {
            forget_members(scope);
            return;
        }
        auto binding=scope.find(u.at(i));
        if (binding.value==none) return;
        auto id=emit(i,Kind::unknown,State::unknown);
        scope.changes[u.at(i)]={binding.declaration,id,State::unknown};
    }

    // Preserve the uncertainty of compound expressions. Embedded assignments
    // must not leave a guard attached to the previous version of a local.
    Id unknown(Scope& scope,Index i,Index end) {
        gap();
        forget_members(scope);
        for (auto j=i;j<end;++j) {
            auto word=u.at(j);
            if (interpolated(j) || (helpers.captures.contains(word) && u.at(u.angles(j+1,end))=="("))
                forget(scope);
            if (word=="ref" || word=="out") invalidate(scope,j+1);
            if (word=="=" && u.at(j+1)!="=" && u.at(j-1)!="=") {
                if (cs::word(u.at(j-1))) invalidate(scope,j-1);
                else if (u.at(j-1)=="?" && u.at(j-2)=="?") invalidate(scope,j-3);
                else if (u.at(j-1)!="!" && u.at(j-1)!=">" && u.at(j-1)!="<") {
                    static const cs::Names compound{"+","-","*","/","%","&","|","^"};
                    if (!compound.contains(u.at(j-1)) || !cs::word(u.at(j-2))) throw Unsupported{};
                    invalidate(scope,j-2);
                }
            }
            if ((word=="+" || word=="-") && u.at(j+1)==word) {
                invalidate(scope,j-1);
                invalidate(scope,j+2);
            }
        }
        return emit(i,Kind::unknown,State::unknown,"unknown");
    }

    // A real project declaration supersedes the spelling of a framework shortcut.
    bool resolved_helper(Index name) const {
        return std::binary_search(resolvedHelpers.begin(),resolvedHelpers.end(),pos(name));
    }

    // Require the conventional framework type. Reject shadowing visible
    // in this unit and any other helper that merely shares the method name.
    bool null_helper(const Scope& scope,Index begin,Index name) const {
        if (u.at(name)!="ThrowIfNull" || u.at(name-2)!="ArgumentNullException" ||
            resolved_helper(name)) return false;
        if (name!=begin+2 && !(name==begin+4 && u.at(begin)=="System")) return false;
        auto receiver=u.at(begin);
        if (u.type_names.contains(u.at(name-2)) || u.aliases.contains(receiver) ||
            scope.find(receiver).value!=none || declaration.generics.contains(receiver)) return false;
        auto fields=u.fields.find(declaration.owner);
        return fields==u.fields.end() || !fields->second.contains(receiver);
    }

    // A typed out argument declares a local in the enclosing scope. Its
    // output is unknown, but unrelated definitions survive the call.
    Id output_local(Scope& scope,Index name) {
        method.incomplete=true;
        if (u.at(name)=="_") return emit(name,Kind::unknown,State::unknown,"discard");
        auto id=emit(name,Kind::assignment,State::unknown);
        scope.changes[u.at(name)]={id,id,State::unknown};
        return id;
    }

    // Nested calls are evaluated before the enclosing call. Never connect
    // argument and result directly, as the callee might ignore that input.
    Id call(Scope& scope,Index begin,Index name,Index open,Index end,unsigned depth,bool standalone=false) {
        Invocation invocation{pos(name),{}};
        invocation.conditional=scope.conditional;
        if (begin<name) {
            invocation.receiver=u.join(begin,name-1);
            invocation.receiverVersion=scope.find(u.at(begin)).value;
            if (u.at(begin-1)!="new") invocation.receiverValue=receiver_value(scope,begin,name);
            // Bind both db.Rows.Add and this.db.SaveChanges to this
            // instance's latest db assignment. An initializer on a different
            // object with a db property cannot break that association.
            if (invocation.receiverVersion==none) {
                auto root=u.at(begin)=="this" ? begin+2 : begin;
                if (root<name && (root!=begin || field(scope,begin)))
                    invocation.receiverVersion=last_binding(scope,{instance,std::string(u.at(root))}).value;
            }
        }
        std::vector<Index> writes;
        struct Passed { View name; Id version,argument; };
        std::vector<Passed> passed;
        Test check;
        for (auto i=open+1;i<end;) {
            auto limit=u.comma(i,end);
            Argument arg;
            if (cs::word(u.at(i)) && u.at(i+1)==":") {
                arg.name=u.at(i);
                i+=2;
            }
            bool output=u.at(i)=="out";
            arg.byReference=output || u.at(i)=="ref" || u.at(i)=="in";
            if (arg.byReference) {
                bool mutable_arg=u.at(i)!="in";
                ++i;
                if (output && i+1<limit && cs::word(u.at(limit-1)) && local(i,limit-1)) {
                    arg.value=output_local(scope,limit-1);
                } else if (mutable_arg) {
                    auto target=i;
                    auto stop=limit;
                    while (u.at(target)=="(" && u.next(target)==stop) { ++target; --stop; }
                    if (target+1!=stop || !cs::word(u.at(target))) throw Unsupported{};
                    writes.push_back(target);
                }
            }
            if (i>=limit) throw Unsupported{};
            if (invocation.args.empty() && !arg.byReference && path_last(i,limit)==limit-1 &&
                (arg.name.empty() || arg.name=="argument") && null_helper(scope,begin,name) &&
                (scope.find(u.at(i)).value!=none || field(scope,i) || u.at(i)=="this")) {
                check={i,true,none,limit-1};
                check_operand(scope,check);
                arg.value=check.evidence;
            } else if (output) {
                if (arg.value==none) arg.value=emit(i,Kind::unknown,State::unknown,"unknown");
            } else arg.value=expression(scope,i,limit,depth+1);
            if (standalone && !arg.byReference && method.values[arg.value].kind==Kind::read) {
                auto token=operand(i,limit);
                if (token!=cs::none) {
                    auto key=u.at(token);
                    passed.push_back({key,scope.find(key).value,arg.value});
                }
            }
            invocation.args.push_back(std::move(arg));
            i=limit+1;
        }
        if (invocation.receiverValue!=none) export_members(scope,invocation.receiverValue);
        for (auto& arg:invocation.args) export_members(scope,arg.value);
        for (auto i:writes) invalidate(scope,i);
        if (begin==name && helpers.captures.contains(u.at(name))) forget(scope);
        if (check.token!=cs::none && invocation.args.size()==1) refine(scope,check,true);
        else escape_call(scope,invocation,begin,name);
        // A later argument, ref write or capture can replace the version
        // seen by the callee before this statement actually completes.
        for (auto [key,version,arg]:passed) {
            auto binding=scope.find(key);
            if (version==none || binding.value!=version || binding.state==State::unknown) continue;
            binding.priorArgument=arg;
            scope.changes[key]=binding;
        }
        auto result=emit(name,Kind::result);
        invocation.result=result;
        method.calls.push_back(std::move(invocation));
        return result;
    }

    #include "linq.inc"
    #include "conditions.inc"

    // Resolve only a whole argument, initializer or return expression.
    // Do not mistake a member or coalescing expression for its receiver.
    Id expression(Scope& scope,Index i,Index end,unsigned depth,bool standalone=false) {
        if (depth>80 || i>=end) throw Unsupported{};
        while (u.at(i)=="(" && u.next(i)==end) { ++i; --end; }
        if (i>=end) throw Unsupported{};
        auto token=u.at(i);
        if (i+1==end) {
            if (interpolated(i)) return interpolation(scope,i);
            if (token=="null") return emit(i,Kind::literal,State::null_value);
            if (token=="true" || token=="false" || token=="\"" || token=="'" || token.starts_with('0'))
                return emit(i,Kind::literal,State::nonnull,"literal");
            if (field(scope,i)) return read_member(scope,i,i,access(scope,i,i),Kind::member_read);
            if (cs::word(token)) return read(scope,i);
        }
        bool creation=token=="new";
        auto last=path_last(i,end);
        if (!creation && last==end-1)
            return read_member(scope,i,end-1,access(scope,i,end-1),Kind::member_read);
        if (!creation && last!=cs::none && last+2==end && u.at(last+1)=="!")
            return expression(scope,i,end-1,depth+1);
        if (!creation && last!=cs::none && last+4<end && u.at(last+1)=="?" &&
            u.at(last+2)=="?" && u.at(last+3)=="throw")
            return guarded_value(scope,i,last,end,depth);
        // Expression-bodied setters and inline assignments also yield the
        // assigned value. Evaluate the RHS against the previous version.
        if (!creation && last!=cs::none && last+2<end && u.at(last+1)=="=" &&
            u.at(last+2)!="=" && (last!=i || field(scope,i))) {
            auto slot=access(scope,i,last);
            if (slot.key.owner!=none) {
                auto rhs=expression(scope,last+2,end,depth+1);
                return write_member(scope,slot.key,last,rhs);
            }
        }
        if (token=="(" && u.next(i)<end && local(i+1,u.next(i)-1) && path_last(u.next(i),end)==end-1) {
            // A scalar conversion may invoke an operator. Track its input
            // but do not transfer a null guard to the converted value.
            auto input=expression(scope,u.next(i),end,depth+1);
            auto converted=emit(i,Kind::unknown,State::unknown,"cast");
            method.links.push_back({input,converted,"cast"});
            return converted;
        }
        if (last!=cs::none && (u.at(last+1)=="is" || u.at(last+1)=="!" || u.at(last+1)=="=")) {
            auto test=null_test(i,end);
            if (test.token!=cs::none) {
                check_operand(scope,test);
                return emit(last+1,Kind::unknown,State::unknown,"comparison");
            }
        }
        if (auto special=pipeline(scope,i,end,depth); special!=none) return special;
        if (auto member=result_member(scope,i,end,depth);member!=none) return member;
        Index begin=creation ? i+1 : i;
        Index name=begin;
        while (name+2<end && cs::word(u.at(name)) && u.at(name+1)==".") name+=2;
        auto open=u.angles(name+1,end);
        if (creation) {
            if (u.at(begin)=="{" && u.next(begin)==end) return initialize(scope,i,begin,end-1,depth);
            if (u.at(begin)=="(") open=begin;
            auto brace=open<end && u.at(open)=="(" ? u.next(open) : open;
            if (brace<end && u.at(brace)=="{" && u.next(brace)==end) {
                Id constructor=none;
                if (brace!=open) {
                    if (open!=begin) {
                        call(scope,begin,name,open,brace-1,depth);
                        constructor=method.calls.size()-1;
                    }
                    else if (open+2!=brace) unknown(scope,open,brace);
                }
                auto created=initialize(scope,i,brace,end-1,depth);
                if (constructor!=none) method.calls[constructor].created=created;
                return created;
            }
            if (open==begin && begin+2==end && u.at(begin)=="(")
                return emit(i,Kind::unknown,State::unknown,"new");
        }
        if (cs::word(u.at(name)) && open<end && u.at(open)=="(" && u.next(open)==end) {
            // A user method can shadow nameof. Follow visible calls, but
            // avoid proving a literal from a contextual keyword alone.
            if (!creation && name==i && token=="nameof" && open==i+1 &&
                end==open+3 && cs::word(u.at(open+1)) && width(token)==token.size() &&
                !helpers.has_nameof && scope.find(token).declaration==none)
                return emit(i,Kind::unknown,State::unknown,"unknown");
            auto id=call(scope,begin,name,open,end-1,depth,standalone && !creation);
            if (!creation) return id;
            // Nullable<T>() may represent an absent value. Keep a constructor
            // call available without claiming that its result is non-null.
            if (u.at(name)=="Nullable" || u.aliases.contains(u.at(begin)))
                return emit(i,Kind::unknown,State::unknown,"new");
            auto created=emit(i,Kind::literal,State::nonnull,"new");
            method.calls.back().created=created;
            return created;
        }
        if (auto result=calculation(scope,i,end,depth);result!=none) return result;
        return unknown(scope,i,end);
    }

    // Keep operand dependencies in source order without claiming a value
    // or null proof for potentially overloaded operators. Validate the whole
    // chain before recording any reads, so lambdas and writes stay opaque.
    Id calculation(Scope& scope,Index begin,Index end,unsigned depth) {
        static const cs::Names operators{"+","-","*","/","%","^","<",">"};
        std::vector<std::pair<Index,Index>> terms;
        for (auto i=begin;i<end;) {
            auto start=i;
            auto word=u.at(i);
            if (cs::word(word)) i=path_last(i,end)+1;
            else if (word=="(" || word=="\"" || word=="'" || word.starts_with('0')) i=u.next(i);
            else return none;
            if (i>end) return none;
            terms.emplace_back(start,i);
            if (i==end) break;
            auto op=u.at(i++);
            if ((op=="!" || op=="=" || op=="<" || op==">") && u.at(i)=="=") ++i;
            else if ((op=="<" || op==">") && u.at(i)==op) ++i;
            else if (!operators.contains(op)) return none;
            if (i>=end) return none;
        }
        if (terms.size()<2) return none;
        gap();
        forget_members(scope);
        auto result=emit(terms.front().second,Kind::unknown,State::unknown,"expression");
        for (auto [first,last]:terms) {
            auto input=expression(scope,first,last,depth+1);
            method.links.push_back({input,result,"operand"});
        }
        return result;
    }

    // Recognize simple local declarations without consuming member writes.
    bool local(Index i,Index name) const {
        if (u.at(i)=="const") ++i;
        if (i>=name || !cs::word(u.at(i))) return false;
        ++i;
        while (i+1<name && u.at(i)=="." && cs::word(u.at(i+1))) i+=2;
        i=u.angles(i,name);
        if (u.at(i)=="?") ++i;
        while (i+1<name && u.at(i)=="[" && u.at(i+1)=="]") i+=2;
        return i==name;
    }

    // Evaluate the RHS against the old version, then replace the binding.
    void simple(Scope& scope,Index begin,Index end,unsigned depth) {
        if (begin>=end) return;
        // Awaiting a local is an expression, not a declaration of that name.
        if (u.at(begin)=="await" && width(u.at(begin))==5) {
            expression(scope,begin,end,depth);
            return;
        }
        // Read-modify-write consumes the previous local and the RHS. The
        // operator can be overloaded, so the new value remains uncertain.
        if (begin+3<end && u.at(begin+2)=="=" && (u.at(begin+1)=="+" || u.at(begin+1)=="-")) {
            auto previous=scope.find(u.at(begin));
            if (previous.declaration!=none) {
                gap();
                forget_members(scope);
                auto rhs=expression(scope,begin+3,end,depth+1);
                auto id=emit(begin,Kind::assignment,State::unknown);
                if (previous.value!=none) method.links.push_back({previous.value,id,"operand"});
                method.links.push_back({rhs,id,"operand"});
                scope.changes[u.at(begin)]={previous.declaration,id,State::unknown};
                return;
            }
        }
        auto eq=u.stop(begin,end,{"="});
        if (eq<=begin || !cs::word(u.at(eq-1)) || u.at(eq+1)=="=") {
            expression(scope,begin,end,depth,!scope.deferred && !scope.conditional);
            return;
        }
        Index name=eq-1;
        bool declares=local(begin,name);
        auto old=scope.find(u.at(name));
        if (name==begin && eq<end && u.at(name)=="_" && old.declaration==none && !field(scope,name)) {
            expression(scope,eq+1,end,depth);
            return;
        }
        if (!declares && eq<end && (name>begin || field(scope,begin)) && path_last(begin,eq)==name) {
            expression(scope,begin,end,depth);
            return;
        }
        if (!declares && (name!=begin || eq==end || old.declaration==none)) {
            if (eq<end && (name==begin || u.at(name-1)==".")) {
                // Evaluate a nontrivial receiver before the RHS. A call or
                // index on the left may write a local inside its arguments.
                method.incomplete=true;
                forget_members(scope);
                if (name>begin+2) expression(scope,begin,name-1,depth);
                expression(scope,eq+1,end,depth);
            } else expression(scope,begin,end,depth);
            return;
        }
        Id input=eq==end ? none : expression(scope,eq+1,end,depth);
        auto id=emit(name,Kind::assignment,input==none ? State::unknown : State::inherit);
        if (input!=none) {
            method.links.push_back({input,id,"assign"});
            method.values[id].incomplete |= method.values[input].incomplete;
        }
        scope.changes[u.at(name)]={declares ? id : old.declaration,id,State::inherit,{},none,owner_of(input)};
    }

    // Ignore only balanced parentheses around a single operand. A member
    // access or compound boolean expression cannot identify one local.
    Index operand(Index begin,Index end) const {
        while (begin<end && u.at(begin)=="(" && u.next(begin)==end) { ++begin; --end; }
        if (begin+1==end && cs::word(u.at(begin))) return begin;
        return cs::none;
    }

    // A null comparison may address a local or its entire dotted member.
    Test tested_path(Index first,Index end) const {
        while (first<end && u.at(first)=="(" && u.next(first)==end) { ++first; --end; }
        if (first>=end || path_last(first,end)!=end-1) return {};
        return {first,false,none,end-1};
    }

    // Match the complete test. Negation is safe here only when it wraps
    // the entire comparison. The lexer emits '=' and '!' separately.
    Test null_test(Index i,Index end) const {
        bool negate=false;
        while (i<end) {
            if (u.at(i)=="!" && u.at(i+1)=="(" && u.next(i+1)==end) {
                negate=!negate;
                ++i;
            }
            if (u.at(i)!="(" || u.next(i)!=end) break;
            ++i;
            --end;
        }
        if (i>=end) return {};
        Index op=u.stop(i,end,{"is","!","="});
        auto left=tested_path(i,op);
        if (left.token==cs::none || op>=end) return {};
        bool pattern=u.at(op)=="is";
        bool positive=false;
        Index right=op+1;
        if (pattern) {
            positive=u.at(right)=="not";
            if (positive) ++right;
            // An empty property pattern matches every non-null input.
            if (right+2==end && u.at(right)=="{" && u.at(right+1)=="}" && u.at(left.token)!="null") {
                left.positive=positive==negate;
                return left;
            }
        } else {
            if ((u.at(op)!="!" && u.at(op)!="=") || u.at(right)!="=") return {};
            positive=u.at(op)=="!";
            ++right;
        }
        auto second=tested_path(right,end);
        if (second.token==cs::none) return {};
        if (!pattern && u.at(left.token)=="null") std::swap(left,second);
        if (u.at(left.token)=="null" || second.token!=second.last || u.at(second.token)!="null") return {};
        left.positive=positive!=negate;
        return left;
    }

    // Use the same storage identity for a null pattern and ThrowIfNull.
    void check_operand(const Scope& scope,Test& test) {
        if (test.last!=test.token || field(scope,test.token)) {
            auto slot=access(scope,test.token,test.last);
            test.member=slot.key;
            test.evidence=read_member(scope,test.token,test.last,slot,Kind::check);
        } else test.evidence=read(scope,test.token,Kind::check);
    }

    // Keep the incoming value at the check itself. Refinement begins only
    // in the chosen arm, including when this comparison is negated.
    Test condition(Scope& scope,Index i,Index end,unsigned depth) {
        Test test=null_test(i,end);
        if (test.token==cs::none) {
            if (u.at(i)=="!") {
                auto flag=operand(i+1,end);
                if (flag!=cs::none && scope.find(u.at(flag)).value!=none) {
                    read(scope,flag);
                    return {};
                }
            }
            expression(scope,i,end,depth);
            return {};
        }
        check_operand(scope,test);
        if (test.member.path.empty()) {
            if (scope.find(u.at(test.token)).value==none) return {};
        } else if (test.member.owner==none) return {};
        return test;
    }

    // Refine a local binding or one member on the same receiver identity.
    void refine(Scope& scope,Test test,bool yes) {
        if (test.token==cs::none) return;
        auto name=u.at(test.token);
        bool member=!test.member.path.empty();
        auto binding=member ? lookup(scope,test.member) : scope.find(name);
        binding.state=yes==test.positive ? State::guarded : State::null_value;
        binding.guard=binding.state==State::guarded ? pos(test.last) : Pos{};
        binding.evidence=test.evidence;
        if (member) scope.members[test.member]=binding;
        else scope.changes[name]=binding;
    }

    // At a join keep both possible incoming writes. Neither arm's guard
    // dominates a later use unless the other arm has already exited.
    void join(Scope& outer,const Scope& yes,const Scope& no,Index keyword) {
        outer.cutoff=std::max(yes.cutoff,no.cutoff);
        join_members(outer,yes,no,keyword);
        auto merge=[&](View name) {
            auto before=outer.find(name);
            if (before.value==none) return;
            auto a=yes.find(name), b=no.find(name);
            if (a.declaration!=before.declaration) a=before;
            if (b.declaration!=before.declaration) b=before;
            if (a.value==b.value) return;
            auto id=emit(keyword,Kind::unknown,State::unknown,"unknown");
            method.links.push_back({a.value,id,"merge"});
            method.links.push_back({b.value,id,"merge"});
            outer.changes[name]={before.declaration,id,State::unknown};
            method.incomplete=true;
        };
        for (auto& [name,_]:yes.changes) merge(name);
        for (auto& [name,_]:no.changes) if (!yes.changes.contains(name)) merge(name);
    }

    // Model fallthrough and early return/throw for braced and single arms.
    bool branch(Scope& scope,Index& i,Index end,unsigned depth) {
        auto keyword=i++;
        if (u.at(i)!="(" || u.next(i)>end) throw Unsupported{};
        Scope yes{&scope}, no{&scope};
        yes.conditional=no.conditional=true;
        auto close=u.tokens[i].mate;
        if (!compound_tests(scope,yes,no,i+1,close)) {
            auto test=condition(scope,i+1,close,depth);
            yes=Scope{&scope};
            no=Scope{&scope};
            yes.conditional=no.conditional=true;
            refine(yes,test,true);
            refine(no,test,false);
        }
        i=u.next(i);
        // An unsupported operation in a terminating arm can never affect
        // the other arm or a read that follows this conditional.
        bool before=partial_path;
        bool then_exit=statement(yes,i,end,depth+1);
        bool then_partial=partial_path;
        partial_path=before;
        bool else_exit=false;
        if (i<end && u.at(i)=="else") {
            ++i;
            else_exit=statement(no,i,end,depth+1);
        }
        if (then_exit && else_exit) return true;
        partial_path=(!then_exit && then_partial) || (!else_exit && partial_path);
        if (then_exit) scope.commit(no);
        else if (else_exit) scope.commit(yes);
        else join(scope,yes,no,keyword);
        return false;
    }

    // The return keyword (or arrow) remains distinct from the value read.
    void returned(Scope& scope,Index keyword,Index end,unsigned depth) {
        if (keyword+1>=end) { normal_exit(scope); return; }
        auto id=expression(scope,keyword+1,end,depth);
        export_members(scope,id);
        normal_exit(scope);
        auto result=emit(keyword,Kind::returned,State::inherit,"return");
        method.links.push_back({id,result,"return"});
        method.values[result].incomplete |= method.values[id].incomplete;
        method.returns.push_back(result);
    }

    // Capture a possible iteration, not a fixed point. Outer values read in
    // the body may be from prior iterations. Join writes with the empty path
    // and keep the iterator private, even when it hides another declaration.
    void foreach_statement(Scope& scope,Index& i,Index end,unsigned depth) {
        auto keyword=i++;
        if (u.at(i)!="(" || u.next(i)>end) throw Unsupported{};
        auto close=u.tokens[i].mate;
        auto in=u.stop(i+1,close,{"in"});
        if (in+1>=close || !cs::word(u.at(in-1)) || !local(i+1,in-1)) throw Unsupported{};
        auto collection=expression(scope,in+1,close,depth+1);
        gap();
        forget_members(scope);
        Scope body{&scope},empty{&scope};
        body.conditional=true;
        body.deferred=method.values.size();
        auto item=pipeline_step(in-1,collection,"element",Kind::assignment);
        body.changes[u.at(in-1)]={item,item,State::unknown};
        i=close+1;
        if (!statement(body,i,end,depth+1)) join(scope,body,empty,keyword);
    }

    // Advance exactly one statement. Stop at unsupported control transfers
    // rather than extending a lexical guard across a loop or jump.
    bool statement(Scope& scope,Index& i,Index end,unsigned depth) {
        static const cs::Names unsupported{"goto","for","break","continue","while","do","switch",
            "try","catch","finally","using","lock","fixed","yield","unsafe","ref"};
        // A using declaration has ordinary lexical scope. A using statement
        // with a separate body still needs control-flow modelling.
        if (u.at(i)=="using" && u.at(i+1)=="var") ++i;
        if (depth>80 || i>=end || unsupported.contains(u.at(i))) throw Unsupported{};
        if (auto it=u.locals.find(i);it!=u.locals.end()) {
            i=it->second;
            gap();
            return false;
        }
        if (u.at(i)=="if") return branch(scope,i,end,depth);
        if (u.at(i)=="foreach") {
            foreach_statement(scope,i,end,depth);
            return false;
        }
        if (u.at(i)=="{") {
            auto close=u.tokens[i].mate;
            Scope block{&scope};
            ++i;
            bool exits=sequence(block,i,close,depth+1);
            i=close+1;
            if (!exits) scope.commit(block);
            return exits;
        }
        auto begin=i;
        auto semi=u.stop(i,end,{";"});
        if (semi==end) throw Unsupported{};
        i=semi+1;
        if (u.at(begin)=="return") {
            returned(scope,begin,semi,depth);
            return true;
        }
        if (u.at(begin)=="throw") {
            if (begin+1<semi) expression(scope,begin+1,semi,depth);
            return true;
        }
        simple(scope,begin,semi,depth);
        return false;
    }

    // Do not attach guards or returns to unreachable trailing statements.
    bool sequence(Scope& scope,Index i,Index end,unsigned depth) {
        while (i<end) if (statement(scope,i,end,depth)) return true;
        return false;
    }

public:
    Flow(const cs::Unit& unit,const cs::Method& entry,const Node& node,const Helpers& names,
         const cs::Interpolations& fields,const std::vector<Pos>& resolved)
        :u(unit),declaration(entry),helpers(names),holes(fields),resolvedHelpers(resolved) {
        method.pos={node.line,node.column};
        if (!entry.is_static && entry.parent==cs::none) method.owner=entry.owner;
    }

    // Keep evidence obtained before a boundary, with explicit uncertainty.
    Method run() {
        try {
            method.constructor=declaration.constructor && !declaration.is_static;
            parameters();
            Scope root;
            for (Index i=0;i<method.parameters.size();++i) {
                auto id=method.parameters[i];
                root.changes[declaration.parameters[i].name]={id,id};
            }
            if (declaration.begin<declaration.end && u.at(declaration.begin-1)=="=>")
                returned(root,declaration.begin-1,declaration.end,0);
            else if (!sequence(root,declaration.begin,declaration.end,0)) normal_exit(root);
        } catch (Unsupported&) {
            method.incomplete=true;
        }
        if (method.incomplete || !method.normalExits) method.ensures.clear();
        return std::move(method);
    }
};
}

// Use the same preprocessing symbols, declarations and source positions as
// scan_csharp. Invalid lexical input is reported to the source loader.
FileFacts extract_cs(const File& file,const std::vector<std::string>& defines,
                     const std::vector<Pos>& resolvedHelpers) {
    Graph graph;
    cs::Interpolations holes;
    cs::Unit unit{file,cs::Lexer(file.text,defines).run(true,&holes),{},{},{},{},{}};
    cs::Lexer::normalize(unit.tokens);
    cs::Declarations(unit,graph).scope(0,unit.tokens.size());
    FileFacts result;
    result.methods.reserve(unit.methods.size());
    Helpers helpers(unit);
    for (const auto& entry:unit.methods)
        result.methods.push_back(Flow(unit,entry,graph.nodes.at(entry.id),helpers,holes,resolvedHelpers).run());
    return result;
}
}
