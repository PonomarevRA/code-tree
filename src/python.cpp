#include "python_lexer.hpp"
#include "facts.hpp"
#include "wire.hpp"
#include <algorithm>
#include <deque>
#include <unordered_map>
#include <unordered_set>

namespace ct::py {
constexpr Id missing = UINT32_MAX;
using Position = std::pair<Id, Id>;
struct Scope;

struct Binding {
    enum Kind { blocked, function, receiver, imported, localClass } kind = blocked;
    Id node = missing;
    Scope* owner = nullptr;
    Position after{};
    std::string module;
    Text item;
    bool qualified = false;
    Id importLine = 0;
};

// Rebinding anywhere in a function blocks fallback, including calls before the write.
struct Scope {
    Scope* parent;
    Id node;
    bool inClass;
    bool wildcard = false;
    std::unordered_map<Text, Binding> names{};

    Scope* baseClass = nullptr;
    Id lastWildcard = 0;

    // Stop on any override, including conditional definitions and data attributes.
    Id method(Text name) const {
        auto current = this;
        for (unsigned depth = 0; current && depth < 64; ++depth, current = current->baseClass) {
            auto it = current->names.find(name);
            if (it != current->names.end())
                return it->second.kind == Binding::function ? it->second.node : missing;
        }
        return missing;
    }

    // Zero-argument super relies on this method's own receiver and the builtin.
    const Scope* superBase() const {
        auto self = names.find("self");
        if (self == names.end() || self->second.kind != Binding::receiver) return nullptr;
        for (auto scope = this; scope; scope = scope->parent)
            if (scope->names.contains("super")) return nullptr;
        return self->second.owner->baseClass;
    }

    void bind(Text key, Binding value = {}) {
        auto [it, added] = names.try_emplace(key, std::move(value));
        if (!added) it->second = {};
    }

    // Methods search enclosing functions and globals, skipping the class namespace.
    const Binding* lookup(Text name) const {
        for (auto current = this; current; current = current->parent) {
            if (current->wildcard) return nullptr;
            auto it = current->names.find(name);
            if (it != current->names.end()) return &it->second;
        }
        return nullptr;
    }
};

struct Call {
    Scope* scope;
    Token name;
    Text base;
    std::vector<Text> attrs;
    bool viaSuper = false;
};
using Modules = std::unordered_map<std::string, Scope*>;

// Derive importable paths from physical components before replacing separators.
static std::string moduleName(Text path) {
    path.remove_suffix(3);
    std::string name;
    while (!path.empty()) {
        auto end = path.find('/');
        auto partName = path.substr(0, end);
        if (end == Text::npos && partName == "__init__") break;
        if (partName.empty() || !initial(partName.front()) ||
            !std::all_of(partName.begin(), partName.end(), part)) return {};
        if (!name.empty()) name += '.';
        name += partName;
        if (end == Text::npos) break;
        path.remove_prefix(end + 1);
    }
    return name;
}

// Find a separator in the current group, never inside a default expression or annotation.
static size_t findAt(Tokens ts, Text key, Id depth = 0) {
    for (size_t i = 0; i < ts.size(); ++i)
        if (ts[i].depth == depth && ts[i].text == key) return i;
    return ts.size();
}

// Only a declared package prefix can supply a qualified target. A local binding
// in a package initializer hides the child module of the same name.
static Id resolveImport(const Binding& b, const Call& call, const Modules& modules) {
    auto path = b.module;
    size_t index = 0;
    if (!b.item.empty() && !call.attrs.empty()) {
        if (call.attrs.size() != 1) return missing;
        auto parent = modules.find(path);
        if (parent != modules.end() && (!parent->second || parent->second->wildcard ||
            parent->second->names.contains(b.item))) return missing;
        path += ".";
        path += b.item;
    } else if (b.item.empty()) {
        if (call.attrs.empty()) return missing;
        if (b.qualified) {
            // For import a.b.c, only a.b.c.fn is known to have loaded its full path.
            size_t dot = path.find('.');
            while (dot != std::string::npos) {
                size_t nextDot = path.find('.', dot + 1);
                if (index >= call.attrs.size() || call.attrs[index] !=
                    Text(path).substr(dot + 1, nextDot - dot - 1)) return missing;
                auto parent = modules.find(path.substr(0, dot));
                if (parent != modules.end() && (!parent->second || parent->second->wildcard ||
                    parent->second->names.contains(call.attrs[index]))) return missing;
                ++index;
                dot = nextDot;
            }
        }
        if (index + 1 != call.attrs.size()) return missing;
    }
    auto mod = modules.find(path);
    if (mod == modules.end() || !mod->second) return missing;
    auto target = mod->second->lookup(call.attrs.empty() ? b.item : call.attrs.back());
    return target && target->kind == Binding::function ? target->node : missing;
}

// Freeze only local decisions and import lookups while token views are valid.
// Import candidates are resolved after the last file, independent of input order.
static void freeze(const Call& call,const Graph& local,Writer& out,
                   std::unordered_set<std::string>& dependencies,size_t& budget) {
    auto binding=call.scope->lookup(call.base);
    auto& token=call.name;
    out.number(call.scope->node);
    out.number(token.line);
    out.number(token.column);
    out.text(token.text);
    Id target=missing;
    bool receiver=false;
    if (call.viaSuper) {
        if (auto base=call.scope->superBase()) {
            target=base->method(token.text);
            receiver=true;
        }
    } else if (binding && binding->after<=Position{token.line,token.column}) {
        if (binding->kind==Binding::function && call.attrs.empty()) {
            const auto& declaration=local.nodes[binding->node];
            // Module statements execute in source order. A function body can
            // instead look up a global defined after the function declaration.
            if (call.scope->parent || Position{declaration.line,declaration.column}<Position{token.line,token.column})
                target=binding->node;
        }
        else if (binding->kind==Binding::receiver && call.attrs.size()==1) {
            target=binding->owner->method(call.attrs.front());
            receiver=true;
        } else if (binding->kind==Binding::imported) {
            out.number(2);
            out.text(binding->module);
            out.text(binding->item);
            out.number(binding->qualified);
            out.number(Id(call.attrs.size()));
            for (auto part:call.attrs) out.text(part);
            // Changing a package initializer can shadow a previously visible child.
            auto path=binding->module;
            if (!binding->item.empty() && !call.attrs.empty()) path+="."+std::string(binding->item);
            for (;;) {
                if (!dependencies.emplace("py:"+path).second) break;
                if (path.size()+3>budget) throw InvalidSource{};
                budget-=path.size()+3;
                auto dot=path.rfind('.');
                if (dot==std::string::npos) break;
                path.resize(dot);
            }
            return;
        }
    }
    out.number(receiver ? 1 : 0);
    out.number(target);
}

// Collect one file. Block indentation and lexical ownership are intentionally
// separate because Python control-flow suites do not introduce lexical scopes.
class Collector {
    struct Block { Id indent; Scope* scope; bool direct; };
    const File& file;
    Graph& graph;
    std::deque<Scope>& scopes;
    std::vector<Call>& calls;
    Scope* root;
    std::string package;
    bool moduleCalls;
    enum class Decorator { none, unknown, context, asyncContext };
    Decorator decorator = Decorator::none;

    // A single contextlib decorator preserves the method's receiver. Resolve
    // it when the class body executes, before the method name is assigned.
    Decorator contextDecorator(const Scope& outer, Tokens ts) const {
        if (!outer.inClass || outer.parent != root || decorator != Decorator::none ||
            (ts.size() != 2 && ts.size() != 4) || !ts[1].word)
            return Decorator::unknown;
        for (auto scope = &outer; scope; scope = scope->parent) {
            auto found = scope->names.find(ts[1].text);
            if (found == scope->names.end()) {
                if (scope->wildcard) break;
                continue;
            }
            const auto& binding = found->second;
            // A later star import can replace an earlier explicit import.
            if (binding.kind != Binding::imported || binding.module != "contextlib" ||
                binding.importLine <= scope->lastWildcard) break;
            auto name = binding.item;
            if (ts.size() == 4) {
                if (!name.empty() || ts[2].text != ".") break;
                name = ts[3].text;
            }
            if (name == "contextmanager") return Decorator::context;
            if (name == "asynccontextmanager") return Decorator::asyncContext;
            break;
        }
        return Decorator::unknown;
    }

    // A single long enclosing name or import prefix can appear in many records.
    // Bound this expansion independently of the size of the input file.
    size_t remaining = 32 * 1024 * 1024;

    void reserveText(size_t bytes) {
        if (bytes > remaining) throw InvalidSource{};
        remaining -= bytes;
    }

    // In a direct method an unmodified first positional self may refer to its class.
    void parameters(Scope& body, Tokens args, Scope* receiver) {
        bool first = true;
        while (!args.empty()) {
            auto comma = findAt(args, ",", 1);
            auto param = args.first(comma);
            while (!param.empty() && (param[0].text == "*" || param[0].text == "**")) {
                first = false;
                param = param.subspan(1);
            }
            if (!param.empty() && param[0].word) {
                Binding value;
                if (first && receiver && param[0].text == "self") {
                    value.kind = Binding::receiver;
                    value.owner = receiver;
                }
                body.bind(param[0].text, std::move(value));
            }
            first = false;
            if (comma == args.size()) break;
            args = args.subspan(comma + 1);
        }
    }

    // Declarations are retained even if decorators or conditional execution make
    // their eventual binding uncertain. Constructors are outside this call model.
    Scope* declaration(Scope& outer, Tokens head, bool direct) {
        if (head.size() < 2 || !head[1].word) throw InvalidSource{};
        bool cls = head[0].text == "class";
        auto name = head[1];
        std::string signature;
        if (outer.node != missing) {
            signature = graph.nodes[outer.node].signature;
            if (signature.ends_with("()")) signature.resize(signature.size() - 2);
            signature += '.';
        }
        signature += name.text;
        if (!cls) signature += "()";
        reserveText(file.path.size() + signature.size());
        Id id = static_cast<Id>(graph.nodes.size());
        std::string kind = cls ? "class" : outer.inClass ? "method" : "function";
        graph.nodes.push_back({file.path, name.line, name.column, std::string(name.text),
                               kind, std::move(signature), "native-python"});
        auto& body = scopes.emplace_back(Scope{outer.inClass ? outer.parent : &outer, id, cls});
        Binding value;
        if (cls && direct) {
            value.kind = Binding::localClass;
            value.owner = &body;
            value.after = {name.line, name.column};
            // Capture a single already-defined local base at class creation.
            // A later star import may have replaced the earlier class binding.
            if (head.size() == 5 && head[2].text == "(" && head[3].word && head[4].text == ")") {
                auto base = outer.names.find(head[3].text);
                if (base != outer.names.end() && base->second.kind == Binding::localClass &&
                    base->second.after.first > outer.lastWildcard)
                    body.baseClass = base->second.owner;
            }
        } else if (direct) {
            value.kind = Binding::function;
            value.node = id;
            if (outer.node != missing && !outer.inClass) value.after = {name.line + 1, 0};
        }
        outer.bind(name.text, std::move(value));
        if (!cls) {
            size_t start = findAt(head, "("), stop = findAt(head, ")");
            if (start >= stop || stop == head.size()) throw InvalidSource{};
            parameters(body, head.subspan(start + 1, stop - start - 1),
                       direct && outer.inClass ? &outer : nullptr);
        }
        return &body;
    }

    // Resolve leading dots relative to the current package. Never consult sys.path.
    std::string importBase(Tokens ts) const {
        std::string base;
        size_t dots = 0;
        while (dots < ts.size() && ts[dots].text == ".") ++dots;
        if (dots) {
            base = package;
            for (size_t i = 1; i < dots; ++i) {
                auto dot = base.rfind('.');
                if (dot == std::string::npos) return {};
                base.resize(dot);
            }
            if (base.empty()) return {};
            if (dots < ts.size()) base += '.';
        }
        for (auto& token : ts.subspan(dots)) base += token.text;
        return base;
    }

    // Save import aliases with their visibility point and required qualification.
    void imports(Scope& scope, Tokens ts, bool direct) {
        size_t keyword = findAt(ts, "import");
        if (keyword == ts.size()) throw InvalidSource{};
        std::string base;
        if (keyword) base = importBase(ts.subspan(1, keyword - 1));
        auto parts = ts.subspan(keyword + 1);
        if (!parts.empty() && parts.front().text == "(") {
            if (parts.size() < 2 || parts.back().text != ")") throw InvalidSource{};
            parts = parts.subspan(1, parts.size() - 2);
        }
        while (!parts.empty()) {
            if (parts[0].text == "*") {
                scope.wildcard = true;
                scope.lastWildcard = parts[0].line;
                return;
            }
            if (!parts[0].word) throw InvalidSource{};
            auto depth = parts[0].depth;
            auto comma = findAt(parts, ",", depth);
            auto part = parts.first(comma);
            auto as = findAt(part, "as", depth);
            if (as < part.size() && as + 1 >= part.size()) throw InvalidSource{};
            Text key = as < part.size() ? part[as + 1].text : part[0].text;
            Binding value;
            if (direct && (!keyword || !base.empty())) {
                value.kind = Binding::imported;
                value.importLine = ts[0].line;
                if (&scope != root) value.after = {ts[0].line, ts[0].column};
                if (keyword) {
                    reserveText(base.size());
                    value.module = base;
                    value.item = part[0].text;
                } else {
                    for (auto& t : part.first(as)) value.module += t.text;
                    value.qualified = as == part.size() && as > 1;
                }
                if (value.module.size() > 1024 ||
                    std::count(value.module.begin(), value.module.end(), '.') > 100)
                    throw InvalidSource{};
            }
            scope.bind(key, std::move(value));
            if (comma == parts.size()) break;
            parts = parts.subspan(comma + 1);
        }
    }

    // A write to the receiver can hide a class method. A write through a module
    // alias makes subsequent static lookup through that name unsafe.
    void invalidate(Scope& scope, Tokens target) {
        for (size_t i = 0; i < target.size(); ++i) {
            // The index expression in cache[helper(x)] = y only reads helper.
            // Preserve list destructuring such as [a,b] = value.
            if (target[i].text == "[" && i && (target[i-1].word ||
                target[i-1].text == "]" || target[i-1].text == ")")) {
                i += findAt(target.subspan(i), "]", target[i].depth);
                continue;
            }
            if (!target[i].word) continue;
            Text key = target[i].text;
            size_t end = i;
            while (end + 2 < target.size() && target[end + 1].text == ".") end += 2;
            if (end + 1 < target.size() && target[end+1].text == "[") {
                i = end;
                continue;
            }
            auto value = scope.lookup(key);
            if (end != i && value && value->kind == Binding::receiver) {
                if (end == i + 2) value->owner->bind(target[end].text);
            } else {
                scope.bind(key);
            }
            i = end;
        }
    }

    // Walrus expressions in defaults and decorators bind in the enclosing scope.
    void walrus(Scope& scope, Tokens ts) {
        for (size_t i = 1; i < ts.size(); ++i)
            if (ts[i].text == ":=" && ts[i - 1].word) scope.bind(ts[i - 1].text);
    }

    // Assignments in any branch and implicit writes defeat unconditional lookup.
    void writes(Scope& scope, Tokens ts) {
        walrus(scope, ts);
        auto start = ts[0].text;
        if (start == "global" || start == "nonlocal" || start == "del" || start == "case") {
            invalidate(scope, ts.subspan(1));
            if (start == "global") invalidate(*root, ts.subspan(1));
        }
        size_t lhs = 0;
        for (size_t i = 0; i < ts.size(); ++i) {
            Text op = ts[i].text;
            if (op == "as" && i + 1 < ts.size() && ts[i+1].word) scope.bind(ts[i+1].text);
            if (op == "for") {
                auto names = ts.subspan(i + 1);
                auto delimiter = findAt(names, "in", ts[i].depth);
                if (delimiter == names.size()) throw InvalidSource{};
                invalidate(scope, names.first(delimiter));
                i += delimiter;
            }
            if (ts[i].depth || !op.ends_with('=') || op == "==" || op == ">=" ||
                op == "<=" || op == "!=" || op == ":=") continue;
            auto target = ts.subspan(lhs, i - lhs);
            invalidate(scope, target.first(findAt(target, ":")));
            lhs = i + 1;
        }
    }

    // Calling a returned value, as in factory()(), adds an unresolved site at
    // the start of the inner expression. Limit lookbehind for very long chains.
    void returnedCall(Scope& scope, Tokens ts, size_t close) {
        size_t open = close;
        while (open && close - open < 512) {
            --open;
            if (ts[open].depth != ts[close].depth || ts[open].text != "(") continue;
            if (!open || !ts[open - 1].word) return;
            size_t start = open - 1;
            while (start >= 2 && ts[start-1].text == "." && ts[start-2].word) start -= 2;
            Token expr = ts[start];
            expr.text = "<call>";
            calls.push_back({&scope, expr, {}, {}});
            return;
        }
    }

    // A bare identifier or attribute immediately before '(' starts a call.
    // Expressions such as factory().run() retain the outer site as unresolved.
    void scanCalls(Scope& scope, Tokens ts) {
        if (scope.inClass || (scope.node==missing && !moduleCalls)) return;
        static constexpr Text keywords[] = {"if","elif","else","return","yield","from","in","is","not",
            "and","or","for","with","as","except","assert","raise","while","await","del","class"};
        for (size_t i = 0; i + 1 < ts.size(); ++i) {
            auto name = ts[i];
            if (name.text == "lambda") {
                // Do not attribute deferred work to the enclosing function.
                // Arguments following this lambda still execute in the caller.
                auto colon = findAt(ts.subspan(i), ":", name.depth);
                i += colon;
                while (i < ts.size() && ts[i].depth >= name.depth &&
                       !(ts[i].depth == name.depth && ts[i].text == ",")) ++i;
                continue;
            }
            if (ts[i+1].text != "(") continue;
            size_t last = i;
            while (last && ts[last].text == ")") --last;
            size_t first = last;
            while (first >= 2 && ts[first-1].text == "." && ts[first-2].word) first -= 2;
            if (last != i) {
                // Peel only balanced groups around a dotted name. A call
                // returning a callable, e.g. factory(name)(), stays dynamic.
                size_t left = first;
                size_t count = i - last;
                while (count && left && ts[left-1].text == "(") { --left; --count; }
                auto before = left ? ts[left-1].text : Text{};
                bool group = !left || before=="return" || before=="yield" || before=="await" ||
                             before=="=" || before=="(" || before=="," || before==":" || before=="[";
                if (count || !group || !ts[last].word) {
                    returnedCall(scope,ts,i);
                    continue;
                }
                name = ts[last];
            }
            if (!name.word) continue;
            if (std::find(std::begin(keywords), std::end(keywords), name.text) != std::end(keywords))
                continue;
            bool dynamic = first > 0 && ts[first-1].text == ".";
            Call call{&scope, name, dynamic ? Text{} : ts[first].text, {}};
            call.viaSuper = dynamic && first == last && first >= 4 && ts[first-2].text == ")" &&
                            ts[first-3].text == "(" && ts[first-4].text == "super" &&
                            (first == 4 || ts[first-5].text != ".");
            for (size_t j = first+2; j <= last; j += 2) call.attrs.push_back(ts[j].text);
            calls.push_back(std::move(call));
        }
    }

    // A one-line suite may contain several statements separated by semicolons.
    void simple(Scope& scope, Tokens ts, bool direct) {
        while (!ts.empty()) {
            size_t end = findAt(ts, ";");
            auto stmt = ts.first(end);
            if (stmt.empty()) throw InvalidSource{};
            if (stmt[0].text == "from" || stmt[0].text == "import") {
                imports(scope, stmt, direct);
            } else {
                writes(scope, stmt);
                scanCalls(scope, stmt);
            }
            if (end == ts.size()) return;
            ts = ts.subspan(end + 1);
        }
    }

    // Split only compound statements at a colon. Dict literals and annotations
    // are expressions and do not change the indentation stack.
    bool statement(Block& block, Tokens ts, Block& next) {
        Scope& outer = *block.scope;
        if (ts[0].text == "@") {
            walrus(outer, ts);
            decorator = contextDecorator(outer, ts);
            return false;
        }
        bool isAsync = ts[0].text == "async" && ts.size() > 1;
        if (isAsync) ts = ts.subspan(1);
        auto first = ts[0].text;
        bool declares = first == "def" || first == "class";
        static constexpr Text branches[] = {"if","elif","else","while","for","with","try","except",
                                              "finally","match","case"};
        bool compound = std::find(std::begin(branches), std::end(branches), first) != std::end(branches);
        auto colon = findAt(ts, ":");
        if (!declares && (!compound || colon == ts.size())) {
            simple(outer, ts, block.direct);
            return false;
        }
        if (colon == ts.size()) throw InvalidSource{ts.front().line,ts.front().column};
        auto head = ts.first(colon);
        Scope* body = &outer;
        if (declares) {
            walrus(outer, head);
            auto expected = isAsync ? Decorator::asyncContext : Decorator::context;
            bool known = decorator == Decorator::none || (first == "def" && decorator == expected);
            body = declaration(outer, head, block.direct && known);
            decorator = Decorator::none;
        } else {
            writes(outer, head);
            scanCalls(outer, head);
        }
        if (colon + 1 < ts.size()) {
            simple(*body, ts.subspan(colon + 1), declares);
            return false;
        }
        next = Block{0, body, declares};
        return true;
    }

public:
    Collector(const File& source, Graph& result, std::deque<Scope>& arena,
              std::vector<Call>& sites, std::string module,bool captureModuleCalls)
        : file(source), graph(result), scopes(arena), calls(sites),
          root(&scopes.emplace_back(Scope{nullptr, missing, false})), package(std::move(module)),
          moduleCalls(captureModuleCalls) {
        if (!source.path.ends_with("/__init__.py")) {
            auto dot = package.rfind('.');
            package.resize(dot == std::string::npos ? 0 : dot);
        }
    }

    // Validate suite boundaries as logical lines arrive, without recursive descent.
    Scope* read() {
        std::vector<Block> stack{{0, root, true}};
        Lexer lexer(file.text);
        std::vector<Token> line;
        Block next{};
        Id indent;
        bool expectsBody = false;
        while (lexer.next(line, indent)) {
            if (line.empty()) continue;
            const InvalidSource start{line.front().line,line.front().column};
            if (expectsBody) {
                if (indent <= stack.back().indent || stack.size() >= 100) throw start;
                next.indent = indent;
                stack.push_back(next);
            }
            while (indent < stack.back().indent) stack.pop_back();
            if (indent != stack.back().indent) throw start;
            try {
                expectsBody = statement(stack.back(), line, next);
            } catch (InvalidSource& error) {
                if (!error.line) error=start;
                throw;
            }
        }
        if (expectsBody || decorator != Decorator::none) throw InvalidSource{};
        return root;
    }
};

// Collect module-visible names, including those which shadow an imported function.
static Facts scan(const File& file,bool moduleCalls) {
    Facts facts;
    Graph local;
    std::deque<Scope> scopes;
    std::vector<Call> calls;
    auto key=moduleName(file.path);
    if (!key.empty()) facts.provides.push_back("py:"+key);
    try {
        auto root=Collector(file,local,scopes,calls,key,moduleCalls).read();
        Writer names,refs;
        names.number(root->wildcard);
        std::vector<Text> sorted;
        for (auto& [name,_]:root->names) sorted.push_back(name);
        std::sort(sorted.begin(),sorted.end());
        for (auto name:sorted) {
            auto& value=root->names.at(name);
            names.text(name);
            names.number(value.kind==Binding::function ? value.node : missing);
        }
        std::unordered_set<std::string> prefixes;
        size_t budget=32*1024*1024;
        for (auto& call:calls) {
            freeze(call,local,refs,prefixes,budget);
            if (refs.data.size()>budget) throw InvalidSource{};
        }
        facts.requires_keys.assign(prefixes.begin(),prefixes.end());
        facts.nodes=std::move(local.nodes);
        facts.declarations=std::move(names.data);
        facts.references=std::move(refs.data);
    } catch (const InvalidSource& error) {
        facts.errors=1;
        // Rejected modules have no exports. Their opaque provider summary can
        // carry a position without storing tokens or reading the file on update.
        if (error.line) {
            Writer location;
            location.number(error.line);
            location.number(error.column);
            facts.declarations="PYE1"+location.data;
        }
    }
    return facts;
}

// Own only public module bindings. Module and package name collisions remain ambiguous.
class PythonResolver final: public Resolver {
    std::deque<std::string> names;
    std::deque<Scope> roots;
    Modules modules;

    // Import records borrow their string fields only during this lookup.
    Id imported(Reader& input) const {
        Binding b;
        b.module=input.text();
        b.item=input.text();
        b.qualified=input.number();
        Call call{};
        Id count=input.number();
        for (Id i=0;i<count;++i) call.attrs.push_back(input.text());
        return resolveImport(b,call,modules);
    }
public:
    void add(Text path,Id base,const Facts& file) override {
        auto key=moduleName(path);
        if (key.empty()) return;
        auto [it,inserted]=modules.emplace(key,nullptr);
        if (!inserted || file.errors) {
            it->second=nullptr;
            return;
        }
        auto& root=roots.emplace_back(Scope{nullptr,missing,false});
        it->second=&root;
        Reader input{file.declarations};
        root.wildcard=input.number();
        while (!input.empty()) {
            auto& name=names.emplace_back(input.text());
            Id local=input.number();
            Binding b;
            if (local!=missing) {
                if (local>=file.nodes.size()) throw std::runtime_error("invalid Python export");
                b.kind=Binding::function;
                b.node=base+local;
            }
            root.bind(name,std::move(b));
        }
    }

    // Preserve unresolved sites and distinguish self candidates from ordinary bindings.
    void bind(Text,Id base,const Facts& file,Graph& graph) const override {
        Reader input{file.references};
        while (!input.empty()) {
            Id source=input.number();
            if (source==missing) {
                // The semantic pass appends the existing module vertex after all
                // declarations, keeping their local ordinals intact.
                if (file.nodes.empty() || file.nodes.back().kind!="module")
                    throw std::runtime_error("missing Python module call owner");
                source=static_cast<Id>(file.nodes.size()-1);
            }
            Site site{input.number(),input.number(),std::string(input.text()),"bound"};
            Id mode=input.number();
            Id target=missing;
            if (mode==2) target=imported(input);
            else {
                Id local=input.number();
                if (local!=missing) {
                    if (local>=file.nodes.size()) throw std::runtime_error("invalid Python target");
                    target=base+local;
                }
                if (mode==1) site.reason="receiver-candidate";
            }
            if (target==missing) {
                site.reason="unresolved";
                graph.nodes.at(source).unresolved.push_back(std::move(site));
            } else graph.edges.push_back({source,target,std::move(site)});
        }
    }
};
}

ct::Facts ct::scan_python(const File& file,bool moduleCalls) { return py::scan(file,moduleCalls); }
std::unique_ptr<ct::Resolver> ct::py_resolver() { return std::make_unique<py::PythonResolver>(); }

// Retain the original library entry point for callers supplying an in-memory batch.
void ct::python(const std::vector<File>& files,Graph& graph) {
    auto resolver=py_resolver();
    std::vector<Facts> facts;
    Id base=Id(graph.nodes.size());
    for (auto& file:files) {
        if (!file.path.ends_with(".py")) continue;
        auto& f=facts.emplace_back(scan_python(file));
        resolver->add(file.path,base,f);
        base+=Id(f.nodes.size());
    }
    for (auto& f:facts) {
        Graph local;
        local.nodes=f.nodes;
        base=Id(graph.nodes.size());
        resolver->bind({},base,f,local);
        graph.python_errors+=f.errors;
        for (auto& node:local.nodes) graph.nodes.push_back(std::move(node));
        for (auto& edge:local.edges) {
            edge.source+=base;
            graph.edges.push_back(std::move(edge));
        }
    }
}
