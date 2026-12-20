#include "jumps.hpp"
#include "scripts_lexer.hpp"
#include <span>

namespace ct::structure {
namespace {
using Line=std::span<const scripts::Token>;

// Use the same folding and UTF-16 locations as the native script provider.
bool is(Line line,size_t i,Text token) {
    return i<line.size() && !line[i].literal && scripts::equal_fold(line[i].text,token);
}

Point point(const scripts::Token& token) { return {token.line,token.column}; }

// The shared lexer emits digits separately. Join contiguous digits only and
// compare decimal labels as strings, so 0010 matches 10 without conversion.
std::string number(Line& line) {
    size_t count=0;
    for (const auto& token:line) {
        if (token.text.size()!=1 || !scripts::digit(token.text.front()) ||
            token.column!=line.front().column+count) break;
        if (++count>1024) throw Exhausted{};
    }
    if (!count) return {};
    Text digits(line.front().text.data(),count);
    line=line.subspan(count);
    while (digits.size()>1 && digits.front()=='0') digits.remove_prefix(1);
    return std::string(digits);
}

std::string folded(Text name) {
    std::string result(name);
    for (char& c:result) c=scripts::lower(c);
    return result;
}

class Basic {
    Tree& tree;
    Jumps jumps;
    Id parent=module;
    size_t scope=0;
    bool attached=false;
    struct Guard {
        Id bypass;
        size_t firstExit;
    };
    std::vector<Guard> guards;
    std::vector<Id> exits;

    // Separate procedures even when the ordinary scanner omitted a symbol.
    // A fresh module region after End Sub cannot inherit the last local label.
    void boundary(Id id) {
        ++scope;
        parent=id;
        guards.clear();
        exits.clear();
        attached=false;
    }

    // Attach a routine only if its outline contains an actual transfer.
    void branch(Point at,Text name) {
        if (parent!=module && !attached) {
            tree.attach(module,parent);
            attached=true;
        }
        jumps.go(scope,parent,at,name);
    }

    // Match named procedures after optional visibility modifiers. Property
    // accessors have distinct labels even without native declaration nodes.
    bool procedure(Line line) {
        if (is(line,0,"exit")) return false;
        if (is(line,0,"end")) {
            if (!is(line,1,"sub") && !is(line,1,"function") && !is(line,1,"property") &&
                !is(line,1,"get") && !is(line,1,"set")) return false;
            boundary(module);
            return true;
        }
        for (size_t i=0;i<line.size() && line[i].identifier;++i) {
            if (is(line,i,"declare") || is(line,i,"delegate")) return false;
            // Distinguish VB accessors from VBA Get #file and Set obj = ...
            if (is(line,i,"property") || ((is(line,i,"get") || is(line,i,"set")) &&
                (is(line,i+1,"(") || i+1==line.size()))) {
                boundary(module);
                return true;
            }
            if ((is(line,i,"sub") || is(line,i,"function")) && i+1<line.size() &&
                line[i+1].identifier) {
                boundary(tree.declaration(point(line[i+1])));
                return true;
            }
        }
        return false;
    }

    // A plain exit blocks fallthrough even when separated by colons.
    bool terminates(Line part) const {
        if (is(part,0,"exit")) return is(part,1,"sub") || is(part,1,"function") || is(part,1,"property");
        return is(part,0,"return") || is(part,0,"throw") || is(part,0,"stop") ||
               (is(part,0,"end") && part.size()==1);
    }

    // Accept only a direct target occupying the complete statement. ON ERROR
    // and ON expression GOTO lists are not unconditional transfers.
    void transfer(Line part,bool shortForm=false) {
        if (part.empty()) return;
        auto site=point(part.front());
        if (is(part,0,"goto")) part=part.subspan(1);
        else if (is(part,0,"go") && is(part,1,"to")) part=part.subspan(2);
        else {
            if (terminates(part)) jumps.stop(scope);
            if (!shortForm) return;
            auto target=number(part);
            if (!target.empty() && part.empty()) branch(site,target);
            return;
        }
        if (part.size()==1 && part.front().identifier)
            branch(site,folded(part.front().text));
        else {
            auto target=number(part);
            if (!target.empty() && part.empty()) branch(site,target);
        }
    }

    // An ELSE starts at the untaken branch of the guard. Fallthrough from
    // the previous arm reaches End If directly, bypassing the new body.
    void alternative(bool elseIf) {
        if (guards.empty()) return;
        auto& guard=guards.back();
        exits.push_back(jumps.branch(scope));
        jumps.stop(scope);
        jumps.join(scope,guard.bypass);
        guard.bypass=elseIf?jumps.branch(scope):module;
    }

    // Rejoin the optional bypass and all completed arms of this block only.
    void end_if() {
        if (guards.empty()) return;
        auto guard=guards.back();
        guards.pop_back();
        jumps.join(scope,guard.bypass);
        while (exits.size()>guard.firstExit) {
            jumps.join(scope,exits.back());
            exits.pop_back();
        }
    }

    // Track block IF and one-line THEN/ELSE arms. The latter can use the
    // classic BASIC shorthand IF condition THEN 100 ELSE 200.
    void statement(Line part,size_t& inlineDepth) {
        if (part.empty() || procedure(part)) return;
        if (is(part,0,"endif") || (is(part,0,"end") && is(part,1,"if"))) {
            end_if();
            return;
        }
        if (is(part,0,"if") || is(part,0,"elseif")) {
            size_t then=1;
            while (then<part.size() && !is(part,then,"then")) ++then;
            if (then==part.size()) return;
            if (is(part,0,"if")) {
                guards.push_back({jumps.branch(scope),exits.size()});
                if (then+1<part.size()) ++inlineDepth;
            } else alternative(true);
            part=part.subspan(then+1);
            size_t split=0;
            while (split<part.size() && !is(part,split,"else")) ++split;
            transfer(part.first(split),true);
            if (split<part.size()) {
                alternative(false);
                transfer(part.subspan(split+1),true);
            }
        } else if (is(part,0,"else")) {
            alternative(false);
            transfer(part.subspan(1),true);
        } else transfer(part);
    }

    // A physical line may have both a line number and a named label.
    // Other colons separate statements, except for the := argument operator.
    void scan(Line line) {
        auto site=point(line.front());
        auto digits=number(line);
        if (!digits.empty()) {
            jumps.label(scope,parent,site,digits);
            if (is(line,0,":")) line=line.subspan(1);
        }
        if (is(line,1,":") && !is(line,2,"=") && line.front().identifier &&
            !terminates(line.first(1))) {
            jumps.label(scope,parent,point(line.front()),folded(line.front().text));
            line=line.subspan(2);
        }
        size_t inlineDepth=0;
        size_t first=0;
        for (size_t i=0;i<line.size();++i) {
            if (!is(line,i,":") || is(line,i+1,"=")) continue;
            statement(line.subspan(first,i-first),inlineDepth);
            first=i+1;
        }
        statement(line.subspan(first),inlineDepth);
        // All colon-separated statements after THEN share the same arm.
        for (size_t i=0;i<inlineDepth;++i) end_if();
    }

public:
    explicit Basic(Tree& tree):tree(tree),jumps(tree) {}

    // Skip the flow graph entirely if no direct transfer syntax is present.
    static bool candidate(Line tokens) {
        for (size_t i=0;i+1<tokens.size();++i) {
            if (is(tokens,i,"goto") || (is(tokens,i,"go") && is(tokens,i+1,"to"))) return true;
            if ((is(tokens,i,"then") || is(tokens,i,"else")) &&
                scripts::digit(tokens[i+1].text.front())) return true;
        }
        return false;
    }

    // Keep line slices borrowed until every label site has been recorded.
    void run(Line tokens) {
        if (!candidate(tokens)) return;
        while (!tokens.empty()) {
            size_t end=1;
            while (end<tokens.size() && tokens[end].line==tokens.front().line) ++end;
            scan(tokens.first(end));
            tokens=tokens.subspan(end);
        }
        jumps.finish();
    }
};
}

// Reuse literal and comment handling. The outer structural transaction drops
// all optional nodes if the lexer rejects the input or exceeds its budget.
void basic_jumps(const File& file,Text language,Tree& tree) {
    auto kind=language=="native-vbnet"?scripts::Lang::vb:scripts::Lang::vba;
    Basic(tree).run(scripts::Lexer(file.text,kind).run());
}
}
