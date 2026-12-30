// Static shell subset. Source, eval, command substitution and expansions are never executed.
#include "native_diagnostic.hpp"
#include "facts.hpp"
#include "wire.hpp"
#include <algorithm>
#include <filesystem>
#include <unordered_set>

namespace ct {
// Only a shell shebang disambiguates generic configure templates.
bool shell_template(std::string_view path,std::string_view source) {
    if (!path.ends_with(".in") || path.ends_with(".sh.in") || path.ends_with(".bash.in")) return true;
    if (source.starts_with("\xef\xbb\xbf")) source.remove_prefix(3);
    if (!source.starts_with("#!")) return false;
    source.remove_prefix(2);
    auto token=[&]() {
        auto start=source.find_first_not_of(" \t");
        if (start==source.npos) return std::string_view{};
        source.remove_prefix(start);
        auto value=source.substr(0,source.find_first_of(" \t\r\n"));
        source.remove_prefix(value.size());
        return value;
    };
    auto command=token();
    if (command=="/usr/bin/env") command=token();
    auto base=command.substr(command.rfind('/')+1);
    return base=="sh" || base=="ash" || base=="bash";
}
}

namespace ct::shell {
using View=std::string_view;
using String=std::string;
struct Invalid {};
struct Token { View text; Id line, column; };
struct Here { String marker; bool tabs; bool quoted=false; };

// Only plain command names are candidates. Quoted words and paths remain opaque.
static bool name(View text) {
    if (text.empty() || text.size()>512 || (text[0]>='0' && text[0]<='9') || text[0]=='-') return false;
    return text.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-")==View::npos;
}

class Lexer {
    View source;
    size_t pos=0;
    Id line=1,column=1;
    std::vector<Token> tokens;
    std::vector<Here> pending;

    char at(size_t n=0) const { return pos+n<source.size() ? source[pos+n] : '\0'; }
    bool newline() const { return at()=='\n' || at()=='\r'; }
    bool blank() const { return at()==' ' || at()=='\t'; }
    bool boundary() const { return !at() || View(" \t\r\n;|&()<>").find(at())!=View::npos; }

    // Coordinates follow the graph's one-based UTF-16 convention even inside skipped data.
    void step() {
        if (!at()) throw Invalid{};
        unsigned char c=source[pos++];
        if (c=='\r' || c=='\n') {
            if (c=='\r' && at()=='\n') ++pos;
            ++line;
            column=1;
        } else if ((c&192)!=128) column+=1+(c>=240);
    }

    // Skip a quoted word or a balanced expansion. An unterminated region invalidates
    // the file so text inside it cannot be mistaken for declarations or commands.
    void region(char close,unsigned depth,bool arithmetic=false) {
        Id row=line,col=column;
        if (depth>64) throw Invalid{};
        bool commands=(close==')' && !arithmetic) || close=='\x60';
        std::vector<Here> nested;
        bool ansi=close=='\'' && pos>0 && source[pos-1]=='$';
        step();
        while (at()!=close) {
            if (!at()) throw SourceFailure("UNTERMINATED_SHELL_REGION",row,col);
            if (close=='\'' && !ansi) { step(); continue; }
            if (at()=='\\') { step(); step(); continue; }
            // Each command substitution owns its heredocs. Delimiters in
            // document data cannot close this region or expose body text.
            if (commands && newline()) {
                step();
                documents(nested);
            } else if (commands && at()=='<' && at(1)=='<') {
                if (at(2)=='<') { step(); step(); step(); }
                else heredoc(nested);
            } else if (commands && at()=='#' && View(" \t\r\n;|&(").find(source[pos-1])!=View::npos) {
                while (at() && !newline()) step();
            } else if (at()=='$' && (at(1)=='(' || at(1)=='{')) {
                step();
                region(at()=='(' ? ')' : '}',depth+1,at()=='(' && at(1)=='(');
            } else if (close==')' && at()=='(') region(')',depth+1,arithmetic || at(1)=='(');
            else if (at()=='\x60' || (close!='"' && (at()=='\'' || at()=='"'))) region(at(),depth+1);
            else step();
        }
        if (!nested.empty()) throw Invalid{};
        step();
    }

    // A shell word may contain adjacent quoted and unquoted fragments.
    void word() {
        while (!boundary()) {
            if (at()=='\\') { step(); step(); }
            else if (at()=='\'' || at()=='"' || at()=='\x60') region(at(),0);
            else if (at()=='$' && (at(1)=='(' || at(1)=='{')) {
                step();
                region(at()=='(' ? ')' : '}',0,at()=='(' && at(1)=='(');
            } else step();
        }
    }

    // Remove delimiter quoting without interpreting expansions. Multiple documents
    // on one command must be consumed in redirection order at the next newline.
    void heredoc(std::vector<Here>& queue) {
        step();
        step();
        Here here{{},at()=='-'};
        if (here.tabs) step();
        while (blank()) step();
        size_t start=pos;
        char quote=0;
        while (quote || !boundary()) {
            if (newline() || !at() || pos-start>4096) throw Invalid{};
            if (quote && at()==quote) quote=0;
            else if (!quote && (at()=='\'' || at()=='"')) {
                here.quoted=true;
                quote=at();
            }
            else {
                if (at()=='\\' && quote!='\'') { here.quoted=true; step(); }
                here.marker+=at();
            }
            step();
        }
        if (pos==start || queue.size()>=256) throw Invalid{};
        queue.push_back(std::move(here));
    }

    // Consume the operand of a redirection, never a candidate command.
    void redirect() {
        if (at()=='<' && at(1)=='<' && at(2)!='<') {
            heredoc(pending);
            return;
        }
        char op=at();
        step();
        if (at()==op || at()=='&' || at()=='|' || (op=='<' && at()=='>')) step();
        if (op=='<' && at()=='<') step();
        while (blank()) step();
        word();
    }

    // <<- strips leading tabs only. A terminator must match the entire line.
    void documents(std::vector<Here>& queue) {
        for (const auto& h:queue) {
            bool continued=false;
            for (;;) {
                if (!at()) throw Invalid{};
                if (h.tabs) while (at()=='\t') step();
                size_t start=pos;
                while (at() && !newline()) step();
                bool end=!continued && source.substr(start,pos-start)==h.marker;
                // An unquoted backslash-newline joins physical lines. Do not
                // mistake a marker on the next line for a standalone terminator.
                size_t tail=pos;
                if (!h.quoted)
                    while (tail>start && source[tail-1]=='\\') --tail;
                continued=(pos-tail)%2;
                if (newline()) step();
                if (end) break;
            }
        }
        queue.clear();
    }

    // The token list borrows one input buffer and is discarded after scanning.
    void emit(View text,Id row,Id col) {
        if (tokens.size()>=1024*1024) throw Invalid{};
        tokens.push_back({text,row,col});
    }
public:
    explicit Lexer(View text):source(text) {}

    // Comments start only at word boundaries. Backslash-newline joins commands.
    std::vector<Token> run() {
        while (pos<source.size()) {
            Id row=line,col=column;
            size_t start=pos;
            if (blank()) { step(); continue; }
            if (at()=='#') { while (at() && !newline()) step(); continue; }
            if (newline()) {
                step();
                emit("\n",row,col);
                documents(pending);
                continue;
            }
            if (at()=='\\' && (at(1)=='\n' || at(1)=='\r')) { step(); step(); continue; }
            if (at()=='<' || at()=='>') { redirect(); continue; }
            if (at()=='(' && at(1)=='(') region(')',0,true); // Bash arithmetic
            else if (boundary()) {
                char op=at();
                step();
                if (op==';' && at()==';') step();
            } else word();
            View token=source.substr(start,pos-start);
            // Parentheses after a Bash assignment delimit array elements, not commands.
            if (token.ends_with('=') && at()=='(') region(')',0);
            if ((at()=='<' || at()=='>') && token.find_first_not_of("0123456789")==View::npos) continue;
            emit(token,row,col);
        }
        if (!pending.empty()) throw Invalid{};
        return std::move(tokens);
    }
};

// Match local commands first. A single explicit source directive can name a
// script template by its installed basename. No variable expansion is performed.
class Scanner {
    const File& file;
    const std::vector<Token> tokens;
    const String prefix;
    Facts facts;
    String library,basename_key,relative_key;
    size_t directives=0;

    // Relative source paths resolve lexically beside the caller. A leading
    // variable permits only a basename hypothesis. It is never expanded, so
    // the runtime directory may still differ from the sole indexed candidate.
    void include(View path) {
        if (path.empty() || path.size()>4096) return;
        bool single=path.front()==39;
        if (path.size()>1 && (path.front()=='"' || single) && path.front()==path.back())
            path=path.substr(1,path.size()-2);
        auto leaf=path.substr(path.rfind('/')+1);
        if (!leaf.ends_with(".sh") || !name(leaf.substr(0,leaf.size()-3))) return;
        ++directives;
        if (directives>1 || path.starts_with('/')) return;
        if (path.starts_with('$') && !single) {
            auto variable=path.substr(1,path.find('/')-1);
            if (variable.starts_with('{') && variable.ends_with('}'))
                variable=variable.substr(1,variable.size()-2);
            if (name(variable) && variable.find('-')==View::npos)
                library="shell:include:"+String(leaf)+":";
            return;
        }
        if (path.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-./")!=View::npos)
            return;
        auto target=std::filesystem::path(file.path).parent_path()/path;
        auto normalized=target.lexically_normal().generic_string();
        if (!normalized.starts_with("../")) library="shell:path:"+normalized+":";
    }

    // A library identity exists even when the script defines no functions.
    // The resolver can then reject two equal basenames with disjoint names.
    void register_library() {
        View path=file.path;
        if (path.ends_with(".sh.in")) path.remove_suffix(3);
        if (!path.ends_with(".sh")) return;
        relative_key="shell:path:"+String(path)+":";
        basename_key="shell:include:"+String(path.substr(path.rfind('/')+1))+":";
        declarations.number(UINT32_MAX);
        declarations.text(basename_key);
        declarations.text("shell:library");
        facts.provides.push_back(basename_key);
    }

    Writer declarations,references;
    std::unordered_set<View> declared,required;
    struct Call { Id caller; size_t token; };
    std::vector<Call> calls;
    size_t budget=32*1024*1024;

    View at(size_t i) const { return i<tokens.size() ? tokens[i].text : View{}; }

    // Bound repeated path and identifier expansion independently of the input size.
    String key(View command) {
        size_t cost=prefix.size()+2*command.size()+64;
        if (cost>budget) throw Invalid{};
        budget-=cost;
        return prefix+String(command);
    }

    // Recognize POSIX name() { ... } and Bash function name [()] { ... }.
    // Return the opening brace, or the initial position for an ordinary command.
    size_t declaration(size_t i) {
        bool bash=at(i)=="function";
        size_t n=i+bash;
        if (!name(at(n))) return i;
        size_t open=n+1;
        if (at(open)=="(" && at(open+1)==")") open+=2;
        else if (!bash) return i;
        while (at(open)=="\n") ++open;
        if (at(open)!="{") return i;
        auto& t=tokens[n];
        String lookup=key(t.text);
        if (declared.insert(t.text).second) facts.provides.push_back(lookup);
        declarations.number(Id(facts.nodes.size()));
        declarations.text(lookup);
        declarations.number(0);
        declarations.number(UINT32_MAX); // No declared count for positional parameters.
        if (!relative_key.empty()) {
            for (const auto* owner:{&relative_key,&basename_key}) {
                size_t cost=owner->size()+t.text.size()+16;
                if (cost>budget) throw Invalid{};
                budget-=cost;
                String exported=*owner+String(t.text);
                facts.provides.push_back(exported);
                declarations.number(Id(facts.nodes.size()));
                declarations.text(exported);
                declarations.number(0);
                declarations.number(UINT32_MAX);
            }
        }
        facts.nodes.push_back({file.path,t.line,t.column,String(t.text),"function",
                               String(t.text)+"()","native-shell"});
        return open;
    }

    // A missing imported name remains unresolved and can bind after an update.
    void reference(const Call& call) {
        auto& t=tokens[call.token];
        bool local=declared.contains(t.text);
        if (!local && (directives!=1 || library.empty())) return;
        String lookup=key(t.text);
        if (!local) {
            if (library.size()>budget) throw Invalid{};
            budget-=library.size();
            lookup=library+String(t.text);
        }
        if (required.insert(t.text).second) facts.requires_keys.push_back(lookup);
        references.number(call.caller);
        references.number(t.line);
        references.number(t.column);
        references.text(t.text);
        references.text(lookup);
        references.number(0); // Argument expansion is unknown and cannot select an overload.
    }
public:
    explicit Scanner(const File& f):file(f),tokens(Lexer(f.text).run()),prefix("native-shell:"+f.path+":") {}

    // Only a command head may denote a call or a reserved word. Nested functions
    // get their own caller, ordinary brace groups inherit the enclosing caller.
    Facts run() {
        register_library();
        constexpr Id outside=UINT32_MAX;
        std::vector<Id> parents;
        Id caller=outside;
        bool head=true;
        bool pattern=false;
        for (size_t i=0;i<tokens.size();++i) {
            View word=at(i);
            if (pattern) {
                if (word==")" || word=="esac") { pattern=false; head=word==")"; }
                continue;
            }
            if (word==";;") { pattern=true; continue; }
            if (word=="\n" || word==";" || word=="|" || word=="&" || word=="(" || word==")") {
                head=true;
                continue;
            }
            if (!head) continue;
            // Boolean operators inside [[ ]] do not start another command.
            if (word=="[[") {
                while (i<tokens.size() && at(i)!="]]") ++i;
                if (i==tokens.size()) throw Invalid{};
                head=false;
                continue;
            }
            if (caller==outside && (word=="." || word=="source")) include(at(i+1));
            if (word=="case") { pattern=true; continue; }
            if (word=="if" || word=="elif" || word=="then" || word=="else" || word=="while" ||
                word=="until" || word=="do" || word=="!") continue;
            if (word=="}") {
                if (parents.empty()) throw Invalid{};
                caller=parents.back();
                parents.pop_back();
                head=false;
                continue;
            }
            size_t open=declaration(i);
            if (word=="{" || open!=i) {
                parents.push_back(caller);
                if (open!=i) caller=Id(facts.nodes.size()-1);
                i=open;
                continue;
            }
            size_t eq=word.find('=');
            if (eq!=View::npos && name(word.substr(0,eq))) continue;
            if (caller!=outside && name(word)) calls.push_back({caller,i});
            head=false;
        }
        if (!parents.empty()) throw Invalid{};
        if (directives==1 && library.starts_with("shell:include:")) facts.requires_keys.push_back(library);
        for (const auto& call:calls) reference(call);
        std::sort(facts.provides.begin(),facts.provides.end());
        std::sort(facts.requires_keys.begin(),facts.requires_keys.end());
        facts.declarations=std::move(declarations.data);
        facts.references=std::move(references.data);
        return std::move(facts);
    }
};
}

namespace ct {
// A malformed or resource-limited scan publishes no partial source facts.
Facts scan_shell(const File& file) {
    try { return shell::Scanner(file).run(); }
    catch (const SourceFailure& error) {
        return error.rejected();
    } catch (const shell::Invalid&) {
        Facts rejected;
        rejected.errors=1;
        return rejected;
    }
}
}
