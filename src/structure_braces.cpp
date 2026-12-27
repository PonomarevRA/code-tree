#include "structure.hpp"
#include "jumps.hpp"
#include "csharp_lexer.hpp"
#include "modern_lexer.hpp"
#include <algorithm>

namespace ct::structure {
namespace {
using Tokens=std::vector<Token>;

// Adapt each language's active, literal-aware token stream. Normalize
// delimiter links in both directions without retaining any source in facts.
template<class Sequence>
Tokens normalize(const Sequence& source) {
    if (source.size()>(1u<<20)) throw Exhausted{};
    Tokens tokens;
    tokens.reserve(source.size());
    for (auto& input:source) {
        Token t{input.text,input.line,input.column};
        if constexpr (requires { input.literal; }) {
            if (input.literal) t.text={};
        }
        size_t other;
        if constexpr (requires { input.mate; }) other=input.mate;
        else other=input.end;
        if (other<source.size()) t.mate=Id(other);
        tokens.push_back(t);
    }
    for (Id i=0;i<tokens.size();++i)
        if (tokens[i].mate!=module) tokens[tokens[i].mate].mate=i;
    return tokens;
}

using Language=extra::Language;
using Lang=modern::Lang;
Tokens tokenize(const File& file,Text language,const std::vector<std::string>& defines) {
    if (language=="native-csharp") return normalize(cs::Lexer(file.text,defines).run());
    static constexpr std::pair<Text,Language> common[]={
        {"native-c",Language::cpp},{"native-cpp",Language::cpp},{"native-java",Language::java},
        {"native-go",Language::go},{"native-typescript",Language::ts},{"native-javascript",Language::js}};
    for (auto [name,kind]:common)
        if (name==language) return normalize(extra::Lexer(file.text,kind).run());
    static constexpr std::pair<Text,Lang> modern[]={
        {"native-rust",Lang::rust},{"native-kotlin",Lang::kotlin},{"native-swift",Lang::swift}};
    for (auto [name,kind]:modern)
        if (name==language) return normalize(modern::Lexer(file.text,kind).run());
    return {};
}

bool identifier(Text s) {
    return !s.empty() && extra::initial(s.front());
}

// Retain scopes and bypass points even for hidden branches or closures.
// Switch dispatch can also skip individual arms up to a later case.
struct Region {
    size_t end;
    Id owner;
    size_t scope;
    Id guard=module;
    bool selection=false;
    bool condition=false;
    Id arm=module;
};
class Outline {
    const Tokens& t;
    Tree& tree;
    Text lang;
    Text source;
    Jumps jumps;
    bool track;
    std::vector<Region> stack;
    std::vector<size_t> braces;
    std::unordered_map<size_t,Id> recovered;
    std::unordered_set<size_t> bodies,tails,lambdas;
    size_t work;

    Text at(size_t i) const { return i<t.size()?t[i].text:Text{}; }
    Id owner() const { return stack.empty()?module:stack.back().owner; }
    size_t scope() const { return stack.empty()?0:stack.back().scope; }
    // Close the innermost arm before merging the bypass of the whole
    // statement. Stops inside an arm still cut paths from labels in it.
    Id leave(size_t i) {
        while (!stack.empty() && stack.back().end<=i) {
            auto& region=stack.back();
            if (region.arm!=module) jumps.join(region.scope,region.arm);
            if (region.condition && at(i)=="else") {
                // The true arm bypasses the entire else. Disconnect its
                // tail before reconnecting the false path into that body.
                auto bypass=jumps.branch(region.scope);
                jumps.stop(region.scope);
                jumps.join(region.scope,region.guard);
                stack.pop_back();
                return bypass;
            }
            if (region.guard!=module) jumps.join(region.scope,region.guard);
            stack.pop_back();
        }
        return module;
    }
    size_t next(size_t i) const {
        if (i<t.size() && t[i].mate!=module && t[i].mate>i) return size_t(t[i].mate)+1;
        return i+1;
    }
    // Keep the optional pass bounded on pathological runs of punctuation.
    void tick() {
        if (!work) throw Exhausted{};
        --work;
    }
    Id declaration(size_t i) const {
        if (i>=t.size()) return module;
        auto it=recovered.find(i);
        return it!=recovered.end()?it->second:tree.declaration(t[i].point());
    }

    // Stop at the surrounding expression boundary. A complete compound
    // statement owns its closing brace, but not the next sibling branch.
    size_t end_of(size_t start,bool expression=false) {
        for (size_t i=start;i<t.size();i=next(i)) {
            tick();
            auto s=at(i);
            if (s=="{" && (!expression || i==start)) return next(i);
            if (s==";" || s=="}" || s==")" || s=="]" || (expression && s==",")) return i;
            if (expression && i>start && t[i].line>t[i-1].line &&
                (s=="let" || s=="var" || s=="const" || s=="if" || s=="for" || s=="return")) return i;
        }
        return t.size();
    }

    // Names are emitted by the ordinary parser. Use its exact anchor to
    // identify the owner even when the file contains overloads.
    void enter(size_t i,Id id) {
        tree.attach(owner(),id);
        for (size_t j=i+1;j<t.size() && j-i<384;j=next(j)) {
            tick();
            auto s=at(j);
            if (s==";" || s=="}" || s==")" || s=="]") break;
            if (s=="{") {
                stack.push_back({next(j),id,i+1});
                bodies.insert(j);
                return;
            }
            if (s=="=>" || s=="=") {
                if (s=="=>" && lang=="native-csharp") bodies.insert(j);
                stack.push_back({end_of(j+1),id,i+1});
                return;
            }
        }
    }

    // Require syntactic type evidence before pairing angles. In particular
    // an ordinary lower-case a < b > c comparison is not a type application.
    size_t close_type(size_t open) {
        if (at(open)=="[") return t[open].mate;
        size_t depth=1;
        for (size_t i=open+1;i<t.size() && i-open<256;i=next(i)) {
            tick();
            auto s=at(i);
            if (s=="<") ++depth;
            else if (s==">") { if (!--depth) return i; }
            else if (s==";" || s=="{" || s=="}" || s=="+" || s=="!" || s=="|" ||
                     s=="=>" || s==")" || s=="=" || s.empty()) return module;
        }
        return module;
    }

    // Java, C++ and Kotlin may put generic parameters before the function
    // name. Recover a C++ template anchor when the lexical binder abstains.
    Id prefix_owner(size_t close,bool cpp) {
        for (auto j=close+1;j<t.size() && j-close<64;++j) {
            tick();
            if (auto id=declaration(j);id!=module) return id;
            auto s=at(j);
            if (s=="(" || s=="{" || s==";") break;
            if (!cpp || !identifier(s)) continue;
            bool type=at(j-1)=="struct" || at(j-1)=="class";
            if (type || at(j+1)=="(") {
                auto id=tree.add(owner(),t[j].point(),type?"class":"function",s);
                recovered[j]=id;
                return id;
            }
        }
        return module;
    }

    // Each group is anchored at its delimiter. Type arguments are names,
    // never literal lengths, expressions or source fragments.
    void generic(size_t i) {
        if (lang=="native-c" || lang=="native-javascript") return;
        bool go=lang=="native-go";
        if (go!=(at(i)=="[")) return;
        auto before=at(i-1);
        bool cpp=lang=="native-cpp" && before=="template";
        // A template can supply the only declaration anchor for its body.
        bool emit=tree.enabled(CT_BLOCK_GENERICS);
        if (!emit && !cpp) return;
        bool capture=lang=="native-cpp" && before=="]" && lambdas.contains(i-1);
        bool prefix=cpp || (lang=="native-kotlin" && before=="fun");
        bool java=lang=="native-java" && (before=="public" || before=="private" || before=="static" ||
            before=="protected" || before=="{" || before==";" || before=="}");
        bool arrow=lang=="native-typescript" && (before=="=" || before=="(" || before=="async");
        bool turbofish=lang=="native-rust" && before=="::";
        if (!prefix && !capture && !java && !arrow && !turbofish && !identifier(before)) return;
        size_t close=close_type(i);
        if (close==module || close<=i+1) return;
        Id direct=declaration(i-1);
        bool params=direct!=module || prefix || capture || java || arrow;
        if (arrow && (at(close+1)!="(" || at(next(close+1))!="=>")) return;
        if (!params && !turbofish) {
            bool upper=before.front()>='A' && before.front()<='Z';
            if (go && at(close+1)!="(" && !upper) return;
            if (!go && !upper && at(close+1)!="(" && at(close+1)!="::" &&
                !(lang=="native-cpp" && at(i-2)=="::")) return;
            if (at(close+1)!="(" && t[i-1].text.data()+before.size()!=t[i].text.data()) return;
        }
        Id parent=direct==module?owner():direct;
        if (prefix || java) {
            parent=prefix_owner(close,cpp);
            if (parent==module || !emit) return;
        }
        Text base=turbofish?at(i-2):before;
        if (!params && !identifier(base)) return;
        auto id=tree.add(parent,t[i].point(),"generic",params?Text("parameters"):base);
        stack.push_back({close+1,id,scope()});
        bool first=true;
        size_t depth=0;
        for (size_t j=i+1;j<close;j=next(j)) {
            tick();
            auto name=at(j);
            if (name=="<") { ++depth; continue; }
            if (name==">" && depth) { --depth; continue; }
            if (depth) continue;
            if (name==",") { first=true; continue; }
            if (!first || !identifier(name) || name=="class" || name=="typename" || name=="const" ||
                name=="in" || name=="out" || name=="extends" || name=="reified") continue;
            if (at(j+1)=="." || at(j+1)=="::") continue;
            tree.add(id,t[j].point(),params?"type_parameter":"type_argument",name);
            first=false;
        }
    }

    // Classify by the separator in the loop header, ignoring nested calls.
    Text loop(size_t i,size_t body) {
        if (at(i)=="foreach") return "foreach";
        size_t first=i+1;
        if (at(first)=="(") ++first;
        for (size_t j=first;j<body;j=next(j)) {
            tick();
            auto s=at(j);
            if (s==";") return "for";
            if (s=="in" || s=="of" || s=="range" ||
                (s==":" && (lang=="native-cpp" || lang=="native-java"))) return "foreach";
        }
        return at(i+1)=="{"?"loop":"for";
    }

    // Conditional bodies can be skipped from their own entry point only.
    // A paired else inherits the bypass from the completed true arm.
    void control(size_t i,Id bypass) {
        auto s=at(i);
        if (at(i-1)=="." || at(i-1)=="?." || tails.contains(i)) return;
        if (s=="loop" && lang!="native-rust") return;
        if (s=="foreach" && lang!="native-csharp") return;
        size_t body=i+1;
        if (s=="for" && at(body)=="await") ++body;
        if (s=="if" && at(body)=="constexpr") ++body;
        if (s!="do" && s!="else" && s!="loop") {
            if (at(body)=="(") body=next(body);
            else if (lang=="native-rust" || lang=="native-go" || lang=="native-swift") {
                for (;body<t.size() && at(body)!="{";body=next(body)) {
                    tick();
                    if (at(body)=="}") return;
                }
            } else return;
        }
        if (body>=t.size() || at(body)==":") return;
        auto kind=(s=="for" || s=="foreach")?loop(i,body):s;
        auto end=end_of(body);
        auto after=end+(at(end)==";");
        if (s=="do" && at(after)=="while") tails.insert(after);
        if (at(body)=="{") bodies.insert(body);
        // A chain of else-if bypasses can outlive the lexical extent of
        // earlier arms. Keep sibling else nodes under the original parent.
        size_t depth=stack.size();
        while (depth && stack[depth-1].end<=i) {
            tick();
            --depth;
        }
        Id parent=depth?stack[depth-1].owner:module;
        auto id=tree.statement(parent,t[i].point(),kind);
        if (track && s!="do" && bypass==module) bypass=jumps.branch(scope());
        bool condition=track && s=="if";
        bool paired=condition || (track && s=="else");
        stack.push_back({paired?after:end,id,scope(),bypass,false,condition});
    }

    // Each top-level C# switch arm has one separator. A second arrow
    // in its value can still introduce a lambda. Skip nested expressions.
    void switch_arms(size_t open) {
        bool pattern=true;
        for (size_t i=open+1;i<t.size() && i<t[open].mate;i=next(i)) {
            tick();
            if (at(i)==",") pattern=true;
            if (pattern && at(i)=="=>") {
                bodies.insert(i);
                pattern=false;
            }
        }
    }

    // Detect closures by the introducer used by each language. Exclude
    // Java switch arms, C# expression-bodied declarations and type arrows.
    void closure(size_t i) {
        auto s=at(i),prev=at(i-1);
        if (bodies.contains(i)) return;
        // The capture list also identifies the type list in []<class T>(T x).
        if (!track && !tree.enabled(CT_BLOCK_LAMBDAS) &&
            !(lang=="native-cpp" && s=="[" && tree.enabled(CT_BLOCK_GENERICS))) return;
        size_t body=i+1;
        if (s=="=>") {
            if (lang!="native-typescript" && lang!="native-javascript" && lang!="native-csharp") return;
            // A TS return annotation can end in '>' or ']' before the arrow.
            if (!identifier(prev) && prev!=")" && tree.callback(t[i].point())==module) return;
            if (prev==")") {
                size_t open=t[i-1].mate;
                auto head=at(open-1);
                if (lang=="native-typescript" && (head==":" || head=="type" ||
                    (head=="=" && at(open-3)=="type"))) return;
            } else if (lang=="native-csharp") {
                auto modifier=at(i-2);
                if (identifier(modifier) && modifier!="async" && modifier!="static" &&
                    modifier!="return" && modifier!="await") return;
            }
        } else if (s=="->" && lang=="native-java") {
            if (at(i-2)=="case" || prev=="default" || (!identifier(prev) && prev!=")")) return;
        } else if (s=="[" && lang=="native-cpp") {
            if (identifier(prev) && prev!="return" && prev!="co_return") return;
            body=next(i);
            if (at(body)=="<") {
                auto close=close_type(body);
                if (close==module) return;
                body=close+1;
            }
            if (at(body)=="(") body=next(body);
            if (at(body)=="mutable") ++body;
            if (at(body)=="noexcept") ++body;
            if (at(body)=="->") {
                while (body<t.size() && at(body)!="{" && at(body)!=";") {
                    tick();
                    ++body;
                }
            }
            if (at(body)!="{") return;
            lambdas.insert(t[i].mate);
        } else if (s=="func" && lang=="native-go" && at(body)=="(") {
            body=next(body);
            if (identifier(at(body)) && at(body+1)=="(") return;
            while (body<t.size() && body-i<48 && at(body)!="{" && at(body)!=";") ++body;
            if (at(body)!="{") return;
        } else if (s=="|" && lang=="native-rust") {
            if (prev!="=" && prev!="(" && prev!="," && prev!="move" && prev!="return" && prev!="{" && prev!=">") return;
            while (body<t.size() && body-i<64 && at(body)!="|" && at(body)!=";") ++body;
            if (at(body)!="|") return;
            ++body;
        } else if (s=="{" && (lang=="native-kotlin" || lang=="native-swift")) {
            auto separator=lang=="native-swift"?"in":"->";
            bool parameters=false;
            for (size_t j=i+1;j<t[i].mate && j-i<64;j=next(j)) {
                if (at(j)==separator || (lang=="native-swift" && at(j).starts_with("$")) ||
                    (lang=="native-kotlin" && at(j)=="it")) { parameters=true; break; }
                if (at(j)==";" || at(j)=="for" || at(j)=="if" || at(j)=="{") break;
            }
            if (!parameters) return;
            body=i;
        } else if (s=="function" && (lang=="native-javascript" || lang=="native-typescript") &&
                   at(body)=="(") body=next(body);
        else return;
        if (body>=t.size()) return;
        auto id=tree.statement(owner(),t[i].point(),"lambda");
        if (track && at(body)=="{") bodies.insert(body);
        stack.push_back({end_of(body,true),id,i+1});
    }

    // A return or goto in a different switch arm need not precede this
    // transfer at runtime. Keep the current owner without adding a node.
    void selection(size_t i) {
        size_t body=i+1;
        if (lang=="native-go") {
            while (body<t.size() && at(body)!="{" && at(body)!="}") {
                tick();
                body=next(body);
            }
        } else if (at(body)=="(") body=next(body);
        else return;
        if (at(body)=="{") {
            bodies.insert(body);
            stack.push_back({next(body),owner(),scope(),jumps.branch(scope()),true});
        }
    }

    // The C# lexer strips @ from identifiers. An escaped @goto is a name,
    // and escaped @case and @default can be ordinary label targets.
    // Only inspect identifier spans, which borrow the original file.
    // The lexer's synthetic numeric tokens never satisfy identifier().
    bool escaped(size_t i) const {
        auto s=at(i);
        return lang=="native-csharp" && identifier(s) &&
               s.data()!=source.data() && s.data()[-1]=='@';
    }

    // Exclude ternary arms, named arguments, fields and switch selectors.
    // Go may start a statement after an implicit semicolon at a newline.
    bool label_start(size_t i) const {
        auto prev=at(i-1);
        if (!i || prev==";" || prev=="}" || prev==":" || prev=="else" || prev=="do") return true;
        if (prev=="{") {
            if (bodies.contains(i-1) || i==1) return true;
            auto before=at(i-2);
            return before=="{" || before==";" || before=="}" || before==":" ||
                   before=="try" || before=="finally" || before=="catch" || before=="defer";
        }
        if (lang=="native-go" && t[i].line>t[i-1].line)
            return identifier(prev) || prev==")" || prev=="]" || prev.empty() ||
                   extra::digit(prev.front()) || ((prev=="+" || prev=="-") && at(i-2)==prev);
        if (prev!=")") return false;
        auto head=at(size_t(t[i-1].mate)-1);
        return head=="if" || head=="for" || head=="while" || head=="foreach" || head=="catch";
    }

    // The declaration scanner can miss local C# functions after a label.
    // Preserve a scope boundary for a typed name followed by a parameter
    // list and body, without inventing a new declaration or call target.
    bool local_function(size_t brace) const {
        if (lang!="native-csharp" || at(brace-1)!=")" || bodies.contains(brace)) return false;
        auto open=size_t(t[brace-1].mate);
        auto name=at(open-1),type=at(open-2);
        if (!identifier(name) || type=="new" || type=="return" || type=="else") return false;
        return identifier(type) || type==">" || type=="]" || type=="?";
    }

    // Direct goto only. Computed targets and C# switch transfers cannot
    // resolve as label names. A transfer in another function never cuts
    // fallthrough in the caller, even if lambda nodes are disabled.
    void transfer(size_t i) {
        auto s=at(i);
        // C# labels are visible only from the enclosing block or nested
        // blocks. Other providers use function-wide label lookup here.
        if (lang=="native-csharp") {
            if (s=="{") braces.push_back(i);
            if (s=="}" && !braces.empty()) braces.pop_back();
        }
        if (s=="switch" && !escaped(i)) {
            selection(i);
        } else if ((s=="case" || s=="default") && !escaped(i) && at(i-1)!="goto" &&
                   !stack.empty() && stack.back().selection) {
            auto& region=stack.back();
            if (region.arm!=module) jumps.join(region.scope,region.arm);
            region.arm=jumps.branch(region.scope);
        } else if (s=="{" && local_function(i)) {
            bodies.insert(i);
            stack.push_back({next(i),owner(),i+1});
        } else if (lang=="native-csharp" && s=="delegate" && !escaped(i)) {
            // Anonymous delegates have their own namespace for labels.
            size_t body=at(i+1)=="("?next(i+1):i+1;
            if (at(body)=="{") {
                bodies.insert(body);
                stack.push_back({next(body),owner(),i+1});
            }
        } else if (s=="goto" && !escaped(i)) {
            auto target=at(i+1);
            if (!identifier(target) || ((target=="case" || target=="default") && !escaped(i+1))) {
                jumps.stop(scope());
                return;
            }
            auto end=at(i+2);
            bool implicit=lang=="native-go" && (end=="}" || i+2==t.size() || t[i+2].line>t[i+1].line);
            if (end==";" || implicit)
                jumps.go(scope(),owner(),t[i].point(),target,false,i);
        } else if (at(i+1)==":" && identifier(s) && label_start(i)) {
            if (!escaped(i) && (s=="default" || s=="case" ||
                (lang=="native-cpp" && (s=="public" || s=="private" || s=="protected")))) return;
            if (braces.empty()) jumps.label(scope(),owner(),t[i].point(),s);
            else jumps.label(scope(),owner(),t[i].point(),s,braces.back(),next(braces.back()));
        } else if ((s=="return" || s=="throw" || s=="co_return") && !escaped(i))
            jumps.stop(scope());
    }

public:
    Outline(const Tokens& tokens,Tree& result,Text language,Text input):
        t(tokens),tree(result),lang(language),source(input),jumps(tree),
        track(tree.enabled(CT_BLOCK_LOOPS) && (lang=="native-c" || lang=="native-cpp" ||
              lang=="native-csharp" || lang=="native-go") && source.find("goto")!=Text::npos &&
              std::any_of(t.begin(),t.end(),[](const Token& token){ return token.text=="goto"; })),
        work(4096+tokens.size()*32) {}

    // All nested regions are half-open. The stack avoids recursive visits
    // even on deeply nested input. The caller discards failed outlines.
    void run() {
        for (size_t i=0;i<t.size();++i) {
            Id bypass=leave(i);
            if (auto id=declaration(i);id!=module) enter(i,id);
            auto s=at(i);
            if (s=="{" && lang=="native-csharp" && at(i-1)=="switch" && tree.enabled(CT_BLOCK_LAMBDAS))
                switch_arms(i);
            if (track) transfer(i);
            if (s=="<" || s=="[") generic(i);
            if (s=="for" || s=="foreach" || s=="if" || s=="else" || s=="while" || s=="loop" || s=="do")
                control(i,bypass);
            else if (s=="=>" || s=="->" || s=="[" || s=="func" || s=="|" || s=="{" || s=="function")
                closure(i);
        }
        leave(t.size());
        if (track) jumps.finish();
    }
};
}

void braces(const File& file,Text language,const std::vector<std::string>& defines,Facts& facts,uint32_t blocks) {
    auto tokens=tokenize(file,language,defines);
    if (tokens.empty()) return;
    Tree tree(file,facts,blocks);
    Outline(tokens,tree,language,file.text).run();
    tree.finish();
}
}
