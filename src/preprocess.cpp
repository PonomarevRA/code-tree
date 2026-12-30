// File-local preprocessing for semantic scans. No compiler, filesystem or process access.
#include "native_diagnostic.hpp"
#include "header_flags.hpp"
#include "preprocess.hpp"
#include "preprocess_expr.hpp"
#include <algorithm>
#include <set>

namespace ct::pp {
struct Point { Id line,column; };

// One logical line may contain multiple physical lines. Keep their starting
// offsets so a continued directive still points to the original operand.
class Line {
    struct Part { View raw,newline; size_t start; Id line; };
    std::vector<Part> parts;
    size_t row=0,scanned=0;
    Id column=1;
public:
    String text;

    // Remove escaped newlines before looking for comments or directive tokens.
    void read(View& input,Id& line) {
        parts.clear();
        text.clear();
        row=scanned=0;
        column=1;
        append(input,line);
    }

    // Collect one continuation group. A directive can need another group
    // when a block comment spans physical lines without a backslash.
    void append(View& input,Id& line) {
        while (!input.empty()) {
            if (parts.size()>=4096) invalid();
            size_t end=input.find_first_of("\r\n");
            if (end==View::npos) end=input.size();
            View raw=input.substr(0,end);
            input.remove_prefix(end);
            auto newline=input.substr(0,input.starts_with("\r\n") ? 2 : 1);
            input.remove_prefix(newline.size());
            bool continued=!newline.empty() && raw.ends_with('\\');
            if (continued) raw.remove_suffix(1);
            parts.push_back({raw,newline,text.size(),line++});
            text+=raw;
            if (!continued) break;
        }
    }

    // Advance monotonically through original UTF-8. Offsets are byte-based,
    // output locations are one-based UTF-16 code units.
    Point point(size_t offset) {
        while (row+1<parts.size() && parts[row+1].start<=offset) {
            scanned=parts[++row].start;
            column=1;
        }
        auto& part=parts[row];
        if (offset<scanned || offset>=part.start+part.raw.size()) invalid();
        while (scanned<offset) {
            unsigned char c=part.raw[scanned-part.start];
            ++scanned;
            if ((c&192)!=128) column+=1+(c>=240);
        }
        return {part.line,column};
    }

    // A split identifier is represented by its first fragment and a spelling
    // override. Mask the remaining fragments without shifting subsequent sites.
    String join(size_t begin,size_t end) {
        if (parts.size()==1) return {};
        auto next=std::upper_bound(parts.begin(),parts.end(),begin,
            [](size_t index,const Part& part){return index<part.start;});
        if (next==parts.end() || next->start>=end) return {};
        if (end-begin>1024) invalid();
        auto name=text.substr(begin,end-begin);
        std::fill(text.begin()+next->start,text.begin()+end,' ');
        return name;
    }

    // Preserve the physical newline sequence. Replace comments with one space
    // per UTF-16 unit, rather than per UTF-8 byte, to keep adjacent columns stable.
    void write(String& output,bool keep) const {
        for (const auto& part:parts) {
            if (keep) {
                for (size_t i=0;i<part.raw.size();++i) {
                    char c=text[part.start+i];
                    unsigned char original=part.raw[i];
                    if (c!=' ' || original<128) output+=c;
                    else if ((original&192)!=128) output.append(1+(original>=240),' ');
                }
            }
            output+=part.newline;
        }
    }
};

// Accept function aliases only when every argument is forwarded, in order,
// with no other operators. The lexer can then retain the original call tokens.
static String forwarding(View parameters,View replacement) {
    auto target=identifier(replacement);
    replacement=trim(replacement);
    if (target.empty() || !replacement.starts_with('(') || !replacement.ends_with(')')) return {};
    replacement=trim(replacement.substr(1,replacement.size()-2));
    parameters=trim(parameters);
    while (!parameters.empty()) {
        if (parameters=="...") return replacement=="__VA_ARGS__" ? String(target) : String{};
        auto arg=identifier(parameters);
        unsigned depth=0;
        while (replacement.starts_with('(')) {
            replacement=trim(replacement.substr(1));
            ++depth;
        }
        if (arg.empty() || identifier(replacement)!=arg) return {};
        while (depth) {
            replacement=trim(replacement);
            if (!replacement.starts_with(')')) return {};
            replacement.remove_prefix(1);
            --depth;
        }
        parameters=trim(parameters);
        replacement=trim(replacement);
        if (parameters.empty()) break;
        if (!parameters.starts_with(',') || !replacement.starts_with(',')) return {};
        parameters=trim(parameters.substr(1));
        replacement=trim(replacement.substr(1));
    }
    return replacement.empty() ? String(target) : String{};
}

struct Branch { bool parent,chosen,active,has_else,uncertain; };

class Preprocessor {
    Macros macros;
    std::vector<Branch> branches;
    std::vector<Include> includes;
    AppleDirectives* apple;
    std::vector<Alias>& aliases;
    Alias pending{};
    std::vector<MacroSignature>* signatures;
    std::set<String,std::less<>> undefined;
    Line line;
    bool block=false;
    String raw_end;
    size_t budget=32*1024*1024;

    HeaderEvidence* evidence=nullptr;
    static constexpr size_t maxQuoted=128;
    size_t replayedIncludes=0;
    bool firstDirective=true,expectGuard=false,guardClosed=false,exportable=true;

    // Inspect even inactive arms: importing another header can make an
    // otherwise invisible undef or error active. Never infer an empty arm.
    void inspect_mutations(View kind,View input) {
        auto& flags=evidence->flags;
        if (flags.incomplete) return;
        if (kind=="undef" || kind=="error" || kind=="pragma") {
            flags.incomplete=true;
        } else if (kind=="define") {
            // Invalid text in a disabled branch must not fail the first pass.
            size_t length=0;
            while (length<input.size() && part(input[length])) ++length;
            if (!length || length>1024 || flags.opaque.size()>=4096) flags.incomplete=true;
            else flags.opaque.emplace(input.substr(0,length));
        }
    }

    // Admit only unconditional flags, optionally inside a canonical file
    // guard. Other conditions could depend on unavailable build settings.
    void inspect_guard(View kind,View input) {
        if (!evidence || !evidence->header) return;
        inspect_mutations(kind,input);
        if (!exportable) return;
        auto& guard=evidence->flags.guard;
        if (firstDirective && kind=="ifndef") {
            guard=single(input);
            expectGuard=true;
        } else if (expectGuard) {
            exportable=kind=="define" && input==guard;
            expectGuard=false;
        } else if (kind=="endif" && !guard.empty() && branches.size()==1) {
            guardClosed=true;
        } else if (guardClosed || kind=="undef" || kind.starts_with("if") || kind.starts_with("el")) {
            exportable=false;
        }
        firstDirective=false;
    }

    // Retry only simple negative presence tests. With an arbitrary condition
    // a previously short-circuited unknown operand could hide an active error.
    static std::vector<String> required_flags(View kind,View input) {
        if (kind=="ifndef") return {String(single(input))};
        if (kind!="if") return {};
        std::vector<String> result;
        while (input.starts_with('!') && result.size()<32) {
            input.remove_prefix(1);
            if (identifier(input)!="defined") return {};
            input=trim(input);
            bool parens=input.starts_with('(');
            if (parens) input.remove_prefix(1);
            auto name=identifier(input);
            if (name.empty()) return {};
            result.emplace_back(name);
            input=trim(input);
            if (parens) {
                if (!input.starts_with(')')) return {};
                input=trim(input.substr(1));
            }
            if (input.empty()) return result;
            if (!input.starts_with("&&")) return {};
            input=trim(input.substr(2));
        }
        return {};
    }

    // Apply a proved flag at the actual include, respecting prior guard
    // definitions. A subsequent local undef still wins.
    void imported(const Include& source) {
        if (!evidence || evidence->header || source.system) return;
        if (!evidence->imports) {
            if (evidence->quoted.size()<maxQuoted) evidence->quoted.push_back(source);
            else evidence->overflow=true;
            return;
        }
        // A newly activated include was not checked during evidence gathering.
        if (++replayedIncludes>maxQuoted) invalid();
        auto match=evidence->imports->find(source.path);
        if (match==evidence->imports->end()) invalid();
        const auto& flags=match->second;
        if (!flags.guard.empty()) {
            if (auto it=macros.find(flags.guard);it!=macros.end()) {
                if (it->second.uncertain) invalid();
                return;
            }
            // The guard survives an undef of a flag from this header.
            // Re-including it must not silently restore the removed flag.
            define(flags.guard,{});
        }
        for (const auto& name:flags.names)
            if (!macros.contains(name)) define(name,{});
        for (const auto& name:flags.opaque) conditional_definition(name);
    }

    bool enabled() const { return branches.empty() || branches.back().active; }

    // Define names through a shared path for source directives and build flags.
    void define(View name,View value,bool function=false,View parameters={},bool declared=false) {
        if (name.empty() || macros.size()>=65536 || value.size()>1024*1024) invalid();
        value=trim(value);
        charge(budget,name.size()+value.size()+64);
        Macro definition{String(value),{},function};
        definition.declared=declared;
        if (auto erased=undefined.find(name);erased!=undefined.end()) undefined.erase(erased);
        if (function) {
            definition.alias=forwarding(parameters,value);
            // A local feature probe may supply a literal fallback for every
            // argument. Recognize this shape without emulating a compiler.
            auto param=identifier(parameters);
            definition.identity=signatures && !param.empty() && trim(parameters).empty() && value==param;
            definition.unary_constant=!param.empty() && trim(parameters).empty() &&
                !value.empty() && std::all_of(value.begin(),value.end(),digit);
        } else {
            auto other=identifier(value);
            if (value.empty()) definition.alias=other;
        }
        macros.insert_or_assign(String(name),std::move(definition));
    }

    // Parentheses adjacent to the macro name distinguish a function-like define.
    void definition(View input) {
        auto name=identifier(input);
        if (!input.starts_with('(')) { define(name,input,false,{},true); return; }
        auto end=input.find(')');
        if (end==View::npos) invalid();
        define(name,input.substr(end+1),true,input.substr(1,end-1),true);
    }

    // Directives requiring a single name reject trailing expressions.
    static View single(View input) {
        auto name=identifier(input);
        if (name.empty() || !trim(input).empty()) invalid();
        return name;
    }

    // Retain paths, never load headers. A macro-generated header points at the
    // original macro use. Literal paths point at the first character after < or ".
    void include(View input) {
        auto offset=size_t(input.data()-line.text.data());
        bool literal=input.starts_with('<') || input.starts_with('"');
        if (!literal && evidence && evidence->imports) invalid();
        for (unsigned depth=0;!input.starts_with('<') && !input.starts_with('"');++depth) {
            if (depth>=48 || input.empty()) invalid();
            auto name=identifier(input);
            if (name.empty()) invalid();
            input=trim(input);
            if (input.starts_with('(')) {
                arguments(input);
                if (!trim(input).empty()) invalid();
                return; // The path depends on a macro body outside this file.
            }
            if (!input.empty()) invalid();
            auto found=macros.find(name);
            if (found==macros.end() || found->second.function) return;
            input=found->second.body;
            charge(budget,input.size()+8);
        }
        bool system=input.starts_with('<');
        char close=system ? '>' : '"';
        auto end=input.find(close,1);
        if (end==View::npos || end<2 || end>4097 || !trim(input.substr(end+1)).empty()) invalid();
        auto p=line.point(offset+literal);
        charge(budget,end+64);
        includes.push_back({String(input.substr(1,end-1)),p.line,p.column,system});
        if (literal) imported(includes.back());
    }

    // An unknown arm may change a macro, even if the incoming definition is
    // known. A subsequent active definition or undef replaces this state.
    void conditional_definition(View input) {
        auto name=identifier(input);
        if (name.empty()) return;
        if (macros.size()>=65536) invalid();
        charge(budget,name.size()+64);
        Macro unknown;
        unknown.uncertain=true;
        macros.insert_or_assign(String(name),std::move(unknown));
    }

    // Keep one boundary for a suppressed group or an uncertain macro use.
    // Only Apple consumers support partial declarations and need these sites.
    void gap(size_t offset) {
        auto point=line.point(offset);
        charge(budget,16);
        apple->gaps.emplace_back(point.line,point.column);
    }

    // Test both macro presence and value against the same environment.
    Choice condition(View kind,View input) {
        if (kind=="else") return Choice::on;
        if (kind=="if" || kind=="elif") return Condition(macros,budget).test(input);
        auto it=macros.find(single(input));
        if (it!=macros.end() && it->second.uncertain) return Choice::unknown;
        bool positive=kind=="ifdef" || kind=="elifdef";
        return (it!=macros.end())==positive ? Choice::on : Choice::off;
    }

    // Suppress all remaining alternatives when selection is uncertain.
    void choose(Branch& b,View kind,View input,size_t hash) {
        b.active=false;
        if (!b.parent || b.chosen) return;
        auto value=condition(kind,input);
        // Recovery cannot use suppression of an undecidable branch as
        // evidence that an active error disappeared.
        if (value==Choice::unknown && evidence && evidence->imports) invalid();
        if (apple && value==Choice::unknown) {
            b.uncertain=true;
            gap(hash);
        }
        b.active=value==Choice::on;
        b.chosen=value!=Choice::off;
    }

    // In inactive parent scopes only balance controls. A selected arm suppresses
    // all later elif tests, including unsupported code on unreachable branches.
    void directive(View input,size_t hash) {
        auto kind=identifier(input);
        input=trim(input);
        inspect_guard(kind,input);
        if (evidence && !evidence->header && !evidence->imports && kind!="error") {
            evidence->required.clear();
            if (branches.empty() && !evidence->quoted.empty())
                evidence->required=required_flags(kind,input);
        }
        if (kind=="if" || kind=="ifdef" || kind=="ifndef") {
            if (branches.size()>=256) invalid();
            bool inherited=!branches.empty() && branches.back().uncertain;
            Branch branch{enabled(),false,false,false,inherited};
            choose(branch,kind,input,hash);
            branches.push_back(branch);
        } else if (kind=="else" || kind=="elif" || kind=="elifdef" || kind=="elifndef") {
            if (branches.empty() || branches.back().has_else) invalid();
            auto& b=branches.back();
            b.has_else=kind=="else";
            if (b.has_else && !input.empty()) invalid();
            choose(b,kind,input,hash);
        } else if (kind=="endif") {
            if (branches.empty() || !input.empty()) invalid();
            branches.pop_back();
        } else if (!branches.empty() && branches.back().uncertain) {
            if (kind=="define" || kind=="undef") conditional_definition(input);
        } else if (enabled()) {
            if (kind=="define") definition(input);
            else if (kind=="undef") {
                auto name=single(input);
                macros.erase(String(name));
                if (signatures) {
                    charge(budget,name.size()+64);
                    undefined.emplace(name);
                }
            }
            else if (!apple && kind=="include") include(input);
            else if (apple && kind=="import" && input.starts_with('"')) include(input);
            else if (kind=="error") {
                auto p=line.point(hash);
                throw SourceFailure("CPP_ACTIVE_ERROR",p.line,p.column);
            }
        }
    }

    // Classify a locally visible wrapper before considering repository-wide evidence.
    MacroForm macro_form(View name) const {
        if (!signatures) return MacroForm::unknown;
        auto it=macros.find(name);
        if (it!=macros.end()) return it->second.identity ? MacroForm::identity : MacroForm::opaque;
        return undefined.contains(name) ? MacroForm::opaque : MacroForm::unknown;
    }

    // Keep replacement names separate from the source. The scanner substitutes
    // the token view at this location, so longer names never shift later sites.
    void alias(View name,size_t offset) {
        auto joined=line.join(offset,offset+name.size());
        if (joined.empty() && macros.empty() && undefined.empty()) return;
        if (!joined.empty()) name=joined;
        View target=name;
        bool function=false;
        for (unsigned depth=0;;++depth) {
            auto it=macros.find(target);
            if (it==macros.end()) break;
            auto& m=it->second;
            if (m.uncertain) {
                if (!apple) invalid();
                gap(offset);
                return;
            }
            if (depth>=48 || m.alias.empty() || m.alias==target) {
                target=name;
                function=false;
                break;
            }
            charge(budget,target.size()+8);
            target=m.alias;
            function|=m.function;
        }
        auto form=macro_form(name);
        if (target==name && joined.empty()) {
            if (form!=MacroForm::unknown) {
                auto p=line.point(offset);
                charge(budget,32);
                pending={p.line,p.column,{},form};
            }
            return;
        }
        auto p=line.point(offset);
        charge(budget,target.size()+64);
        Alias changed{p.line,p.column,String(target),form};
        if (function) pending=std::move(changed);
        else aliases.push_back(std::move(changed));
    }

    // Hide block comments even across a conditional boundary. Keep byte offsets
    // unchanged until Line::write renders the active text.
    size_t comment(size_t start) {
        auto end=line.text.find("*/",start+(block ? 0 : 2));
        block=end==String::npos;
        end=block ? line.text.size() : end+2;
        std::fill(line.text.begin()+start,line.text.begin()+end,' ');
        return end;
    }

    // Recognize ordinary strings, character constants and multiline C++ raw
    // strings. Comment markers, aliases and directives inside them are opaque.
    size_t quote(size_t start,bool raw) {
        View text=line.text;
        if (raw) {
            auto open=text.find('(',start+1);
            if (open==View::npos || open-start>17) invalid();
            raw_end=")"+String(text.substr(start+1,open-start-1))+'"';
            return open+1;
        }
        char mark=text[start];
        size_t i=start+1;
        while (i<text.size()) {
            char c=text[i++];
            if (c==mark) return i;
            if (c=='\\' && i<text.size()) ++i;
        }
        if (enabled()) invalid();
        return text.size();
    }

    // Locate the first preprocessing token before dispatching '#'. A pending
    // function alias binds only if the next significant token opens a call.
    bool inspect(View& input,Id& number) {
        View text=line.text;
        bool first=raw_end.empty();
        size_t hash=View::npos;
        for (size_t i=0;i<text.size();) {
            if (!raw_end.empty()) {
                auto end=text.find(raw_end,i);
                if (end==View::npos) break;
                i=end+raw_end.size();
                raw_end.clear();
                continue;
            }
            if (block || text.substr(i).starts_with("/*")) {
                i=comment(i);
                // Only the directive reader needs the entire replacement list.
                // Refresh the view after any growth of the underlying string.
                while (block && hash!=View::npos && !input.empty()) {
                    line.append(input,number);
                    text=line.text;
                    i=comment(i);
                }
                continue;
            }
            if (space(text[i])) { ++i; continue; }
            if (text.substr(i).starts_with("//")) {
                std::fill(line.text.begin()+i,line.text.end(),' ');
                break;
            }
            if (pending.line) {
                if (text[i]=='(') aliases.push_back(std::move(pending));
                pending={};
            }
            if (first && text[i]=='#') hash=i;
            first=false;
            if (text[i]=='"' || text[i]=='\'') {
                i=quote(i,false);
                continue;
            }
            if (digit(text[i])) {
                while (i<text.size() && (part(text[i]) || text[i]=='\'')) ++i;
                continue;
            }
            if (!letter(text[i])) { ++i; continue; }
            size_t begin=i++;
            while (i<text.size() && part(text[i])) ++i;
            auto name=text.substr(begin,i-begin);
            if (i<text.size() && text[i]=='"' &&
                (name=="R" || name=="u8R" || name=="uR" || name=="UR" || name=="LR")) {
                i=quote(i,true);
            } else if (hash==View::npos && enabled()) alias(name,begin);
        }
        if (hash==View::npos) return enabled();
        // A raw literal spanning directive lines would require a second
        // logical-line buffer. Never expose its remainder as ordinary code.
        if (!raw_end.empty()) invalid();
        directive(text.substr(hash+1),hash);
        return false;
    }
public:
    explicit Preprocessor(std::vector<Alias>& changed,std::vector<MacroSignature>* exported,AppleDirectives* forApple=nullptr)
        :apple(forApple),aliases(changed),signatures(exported) {}

    // Command-line definitions default to 1. Bare source #define has an empty
    // replacement list and is still visible to #ifdef.
    void option(View input) {
        auto name=identifier(input);
        if (input.empty()) define(name,"1");
        else if (input.front()=='=') define(name,input.substr(1));
        else invalid();
    }

    // Replace only the temporary, single-file buffer after the pass succeeds.
    std::vector<Include> run(File& file,HeaderEvidence* context=nullptr) {
        evidence=context;
        if (evidence) evidence->header=signatures && header_path(file.path);
        View input=file.text;
        String output;
        output.reserve(input.size());
        Id number=1;
        while (!input.empty()) {
            line.read(input,number);
            bool keep=inspect(input,number);
            line.write(output,keep);
        }
        if (!branches.empty() || block || !raw_end.empty()) invalid();
        if (signatures) {
            if (evidence && evidence->header) {
                if (!exportable || !guardClosed) evidence->flags.guard.clear();
                else evidence->flags.opaque.erase(evidence->flags.guard);
            }
            for (const auto& [name,macro]:macros) {
                if (!macro.declared) continue;
                if (exportable && evidence && evidence->header && name!=evidence->flags.guard &&
                    !macro.function && macro.body.empty()) {
                    evidence->flags.names.push_back(name);
                    evidence->flags.opaque.erase(name);
                }
                charge(budget,name.size()+48);
                signatures->push_back({name,macro.identity ? MacroForm::identity : MacroForm::opaque});
            }
            for (const auto& name:undefined) {
                charge(budget,name.size()+48);
                signatures->push_back({name,MacroForm::opaque});
            }
        }
        file.text=std::move(output);
        return std::move(includes);
    }
};
}

namespace ct {
// Do not publish partial aliases or a partial transformed file on a rejected scan.
std::vector<Include> preprocess_headers(File& file,const std::vector<std::string>& defines,std::vector<Alias>& aliases,
                                        std::vector<MacroSignature>* signatures,HeaderEvidence& evidence) {
    std::vector<Alias> changed;
    std::vector<MacroSignature> declarations;
    pp::Preprocessor scanner(changed,signatures ? &declarations : nullptr);
    for (const auto& define:defines) scanner.option(define);
    auto includes=scanner.run(file,&evidence);
    aliases=std::move(changed);
    if (signatures) *signatures=std::move(declarations);
    return includes;
}

// Existing clients retain the single-file entry point.
std::vector<Include> preprocess(File& file,const std::vector<std::string>& defines,std::vector<Alias>& aliases,
                                std::vector<MacroSignature>* signatures) {
    HeaderEvidence evidence;
    return preprocess_headers(file,defines,aliases,signatures,evidence);
}

// Use the same conditional evaluator and source coordinates as C/C++. Explicit
// build definitions can override the default Objective-C language markers.
AppleDirectives preprocess_apple(File& file,const std::vector<std::string>& defines) {
    AppleDirectives result;
    pp::Preprocessor scanner(result.aliases,nullptr,&result);
    if (!file.path.ends_with(".metal")) scanner.option("__OBJC__");
    if (file.path.ends_with(".mm")) scanner.option("__cplusplus");
    for (const auto& define:defines) scanner.option(define);
    result.imports=scanner.run(file);
    return result;
}
}
