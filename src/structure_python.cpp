#include "structure.hpp"
#include "python_lexer.hpp"
#include <algorithm>

namespace ct::structure {
namespace {
using Line=py::Tokens;
Point point(const py::Token& token) { return {token.line,token.column}; }

// Accept explicit type-parameter lists and common type applications. An
// ordinary subscript such as items[i] must not become a generic argument.
bool type_name(Text word) {
    if (!word.empty() && word.front()>='A' && word.front()<='Z') return true;
    for (Text known:{"list","tuple","dict","set","frozenset","type","Callable"})
        if (word==known) return true;
    return false;
}

struct Frame { Id indent,node; };
struct Expression { Id depth,node; bool lambda; };

// Nested brackets delimit type arguments independently of logical line
// breaks. The Python lexer has already paired all groups and hidden strings.
void types(Line line,size_t declaration,Id owner,Tree& tree) {
    std::vector<Frame> groups;
    Id parameters=module;
    for (size_t i=1;i<line.size();++i) {
        const auto& token=line[i];
        while (!groups.empty() && groups.back().indent>=token.depth) groups.pop_back();
        if (token.text=="[" && line[i-1].word &&
            (i==declaration+1 || type_name(line[i-1].text))) {
            if (i+1>=line.size() || !line[i+1].word) continue;
            auto parent=groups.empty()?owner:groups.back().node;
            auto node=tree.add(parent,point(token),"generic",line[i-1].text);
            if (i==declaration+1) parameters=node;
            groups.push_back({token.depth,node});
        } else if (!groups.empty() && token.word && token.depth==groups.back().indent+1 &&
                   (line[i-1].text=="[" || line[i-1].text==",")) {
            bool parameter=groups.back().node==parameters;
            tree.add(groups.back().node,point(token),parameter?"type_parameter":"type_argument",token.text);
        }
    }
}

// The stack is local to one logical statement. A comma after a lambda body
// ends that lambda, while commas in its parameter list do not.
void expressions(Line line,size_t first,Id owner,Tree& tree) {
    std::vector<Expression> active;
    for (size_t i=first;i<line.size();++i) {
        const auto& t=line[i];
        while (!active.empty()) {
            auto& scope=active.back();
            if (scope.depth<t.depth) break;
            if (scope.depth==t.depth && t.text!=";" && (t.text!="," || scope.lambda)) break;
            active.pop_back();
        }
        if (t.text==":" && !active.empty() && active.back().depth==t.depth) active.back().lambda=false;
        Text kind;
        if (t.text=="lambda") kind="lambda";
        else if (t.depth && t.text=="for") kind="foreach";
        else if (t.text=="if") kind="if";
        else continue;
        Id parent=active.empty()?owner:active.back().node;
        active.push_back({t.depth,tree.statement(parent,point(t),kind),kind=="lambda"});
    }
}
}

// Statements are already joined across bracketed lines. Dedent before
// inspecting siblings, including elif, else and one-line control suites.
void python(const File& file,Tree& tree) {
    py::Lexer lexer(file.text);
    std::vector<py::Token> tokens;
    std::vector<Frame> scopes;
    Id indent;
    while (lexer.next(tokens,indent)) {
        while (!scopes.empty() && scopes.back().indent>=indent) scopes.pop_back();
        Id owner=scopes.empty()?module:scopes.back().node;
        size_t start=!tokens.empty() && tokens.front().text=="async"?1:0;
        if (start>=tokens.size()) continue;
        auto& token=tokens[start];
        auto keyword=token.text;
        size_t declaration=tokens.size();
        bool block=false;
        if ((keyword=="def" || keyword=="class") && start+1<tokens.size()) {
            declaration=start+1;
            auto found=tree.declaration(point(tokens[declaration]));
            if (found!=module) {
                tree.attach(owner,found);
                owner=found;
            }
            block=true;
        } else if (keyword=="if" || keyword=="elif" || keyword=="else" ||
                   keyword=="while" || keyword=="for") {
            owner=tree.statement(owner,point(token),keyword=="for"?"foreach":keyword);
            block=true;
        }
        if (block) scopes.push_back({indent,owner});
        if (tree.enabled(CT_BLOCK_GENERICS)) types(tokens,declaration,owner,tree);
        if (tree.enabled(CT_BLOCK_LOOPS|CT_BLOCK_BRANCHES|CT_BLOCK_LAMBDAS))
            expressions(tokens,block?start+1:start,owner,tree);
    }
}
}
