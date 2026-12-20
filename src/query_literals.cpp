#include "query_literals.hpp"
#include "host_literals.hpp"
#include "fragments/detect.hpp"
#include "fragments/parse.hpp"
#include "json_path.hpp"
#include "regex.hpp"
#include "regex_hosts.hpp"
#include "python_literals.hpp"
#include "xml_query/embedded.hpp"
#include "source_locations.hpp"
#include <optional>
#include <unordered_set>

namespace ct::queries {
namespace {
using namespace symbols;
enum class Dialect { none, xpath, xquery, json };

bool query_host(View language) {
    return language=="native-csharp" || language=="native-python" || language=="native-java" ||
        language=="native-cpp" || language=="native-c" || language=="native-javascript" ||
        language=="native-typescript";
}

bool identifier(char c) {
    return c=='_' || (c>='a' && c<='z') || (c>='A' && c<='Z') || (c>='0' && c<='9');
}

// Limit recognition to a short API expression, assignment or annotation.
// A slash alone could be an ordinary path to a file or HTTP endpoint.
Dialect context(View prefix) {
    if (prefix.size()>256) prefix.remove_prefix(prefix.size()-256);
    auto start=prefix.find_last_of(";{}\r\n");
    prefix=trim(prefix.substr(start+1));
    if (prefix.empty()) return Dialect::none;
    // Do not treat the contents of a comment, or an earlier string on the
    // same line, as a receiver name or variable declaration.
    if (auto stop=prefix.find_last_of("\"'");stop!=View::npos) prefix=prefix.substr(stop+1);
    if (auto stop=prefix.rfind("*/");stop!=View::npos) prefix=prefix.substr(stop+2);
    char folded[256];
    for (size_t i=0;i<prefix.size();++i) {
        char c=prefix[i];
        folded[i]=c>='A' && c<='Z'?char(c+32):c;
    }
    View text(folded,prefix.size());
    auto has=[&](View token) {
        auto at=text.rfind(token);
        return at!=View::npos && (!at || !identifier(text[at-1])) &&
               (at+token.size()==text.size() || !identifier(text[at+token.size()]));
    };
    if (has("selecttoken") || has("selecttokens") || has("jsonpath") || has("jpath") ||
        has("json_path") || has("jsonpath_ng") || has("jsonb_path_query")) return Dialect::json;
    if (has("xquery") || has("xquerycompiler") || has("compilequery") || has("xqueryexpression"))
        return Dialect::xquery;
    if (has("xpath") || has("xpathexpression") || has("xpathselectelements") ||
        has("xpathselectelement") || has("xpathevaluate") || has("selectnodes") ||
        has("selectsinglenode") || has("xpathevaluator")) return Dialect::xpath;
    return Dialect::none;
}

// Follow a single adjacent assignment into a direct API argument. Stop on
// an intervening statement, reassignment, comment, scope change or expression.
Dialect assigned(View before,View after) {
    if (!before.ends_with('=')) return Dialect::none;
    before=trim(before.substr(0,before.size()-1));
    size_t i=before.size();
    while (i && identifier(before[i-1])) --i;
    auto name=before.substr(i);
    if (name.empty() || (i && before[i-1]=='.')) return Dialect::none;
    after=trim(after);
    if (after.starts_with(';')) after=trim(after.substr(1));
    after=after.substr(0,after.find_first_of(";{}\n\r=/#'\""));
    for (size_t pos=after.find(name);pos!=View::npos;pos=after.find(name,pos+name.size())) {
        auto prefix=trim(after.substr(0,pos)),suffix=trim(after.substr(pos+name.size()));
        if ((prefix.ends_with('(') || prefix.ends_with(',')) &&
            (suffix.starts_with(')') || suffix.starts_with(','))) return context(prefix);
    }
    return Dialect::none;
}

// A standalone rooted JSONPath or explicit XQuery prolog/FLWOR can also
// identify a query stored in a variable before it reaches an API.
Dialect classify(View text,const Literal& literal) {
    View value=trim(literal.value);
    if (value.size()>16384) return Dialect::none;
    View before=trim(text.substr(literal.start>256?literal.start-256:0,std::min<size_t>(256,literal.start)));
    View after=trim(text.substr(literal.end,128));
    if (before.ends_with('+') || after.starts_with('+') || after.starts_with('"') ||
        after.starts_with('\'') || after.starts_with(".format(")) return Dialect::none;
    if (value.empty()) {
        // An explicit empty selector in Json.NET denotes the current token.
        if (before.ends_with("SelectToken(") || before.ends_with("SelectTokens(")) return Dialect::json;
        return Dialect::none;
    }
    if (value.starts_with("$.") || value.starts_with("$[")) return Dialect::json;
    if (value.starts_with("xquery version ") ||
        ((value.starts_with("for $") || value.starts_with("let $")) && value.find("return ")!=View::npos))
        return Dialect::xquery;
    auto mode=context(before);
    if (mode==Dialect::none) mode=assigned(before,after);
    if (mode==Dialect::xpath && value.find_first_of("/@[$(:*") == View::npos) return Dialect::none;
    if (mode==Dialect::xquery && value.find_first_of("/$({<") == View::npos) return Dialect::none;
    return mode;
}

// Convert UTF-16 coordinates from the decoded query through its escape map
// back to UTF-16 coordinates of the enclosing source file.
class Projection {
    const Locations& where;
    View source;
    std::vector<size_t> lines{0},units;
public:
    Projection(const Literal& literal,View text,const Locations& locations):where(locations),source(text) {
        for (size_t i=0;i<literal.value.size();++i) {
            unsigned char c=literal.value[i];
            if ((c&192)==128) continue;
            units.push_back(literal.offsets[i]);
            if (c>=240) units.push_back(literal.offsets[i]);
            if (c=='\n') lines.push_back(units.size());
        }
    }
    Pos at(Id line,Id column) const {
        if (!line || line>lines.size() || !column) throw Invalid{};
        auto pos=lines[line-1]+column-1;
        if (pos>=units.size() || (line<lines.size() && pos>=lines[line])) throw Invalid{};
        return where(source.substr(units[pos]));
    }
};

uint64_t key(Pos p) { return (uint64_t(p.line)<<32)|p.column; }

// Materialize only validated token spans. The synthetic root is remapped
// to the opening quote by append_query, leaving offset zero for a real token.
Facts parse_fragment(View language,View text) {
    fragments::Writer parsed;
    if (language=="sql" || language=="graphql" || language=="dynamic-linq" ||
        language=="jsonata" || language=="jmespath")
        fragments::parse_data(language,text,parsed);
    else fragments::parse_web_script(language,text,parsed);
    if (!parsed.valid || parsed.items.empty()) return {};
    File input{String(language),{}};
    Output out(input,input.path);
    auto root=out.node({1,Id(text.size()+2)},language,language);
    Locations coordinates(text);
    for (auto& item:parsed.items) {
        if (item.offset>=text.size() || (static_cast<unsigned char>(text[item.offset])&192)==128)
            return {};
        auto pos=coordinates(text.substr(item.offset));
        auto child=out.node(pos,item.name,item.kind);
        out.local_link(root,child,pos,"contains");
    }
    return out.finish();
}

// Stage each literal separately. Collision or parse failure discards the
// query without dropping the host file or a previously accepted expression.
class Collector {
    const File& file;
    Facts& host;
    String provider;
    std::optional<Locations> locations;
    std::unordered_set<uint64_t> occupied;
    size_t budget=8u<<20;
    unsigned attempts=0;

    // Commit a complete embedded graph atomically. A nested regex belongs
    // to its JSONPath root instead of the enclosing source module.
    Id append_query(const Literal& lit,Facts query,View kind,Id parent=missing) {
        if (query.errors || query.nodes.empty()) return missing;
        if (!locations) {
            locations.emplace(file.text);
            for (auto& n:host.nodes) occupied.insert(key({n.line,n.column}));
        }
        Projection projection(lit,file.text,*locations);
        Pos anchor=(*locations)(View(file.text).substr(lit.start));
        auto base=Id(host.nodes.size());
        size_t cost=query.hardware.size();
        std::unordered_set<uint64_t> added;
        for (size_t i=0;i<query.nodes.size();++i) {
            auto& node=query.nodes[i];
            auto pos=i?projection.at(node.line,node.column):anchor;
            if (occupied.contains(key(pos)) || !added.insert(key(pos)).second) return missing;
            node.line=pos.line;
            node.column=pos.column;
            node.file=file.path;
            node.kind="embedded:"+node.kind;
            node.provider=provider;
            if (!i && node.kind!="embedded:regex") node.signature=node.name=kind;
            cost+=128+node.name.size()+node.signature.size()+node.file.size();
            if (cost>budget) return missing;
        }
        Writer links;
        auto emit=[&](Id from,Id to,Pos pos,View name,View reason) {
            links.number(from);
            links.number(to);
            links.number(pos.line);
            links.number(pos.column);
            links.text(name);
            links.text(reason);
        };
        // Missing as a source denotes the module appended by semantic_scan.
        emit(parent,base,anchor,kind,"contains");
        Reader in{query.hardware};
        while (!in.empty()) {
            auto from=in.number(),to=in.number(),line=in.number(),column=in.number();
            auto name=in.text(),reason=in.text();
            if (from>=query.nodes.size() || to>=query.nodes.size()) throw Invalid{};
            emit(base+from,base+to,projection.at(line,column),name,reason);
        }
        budget-=cost;
        occupied.insert(added.begin(),added.end());
        host.hardware+=links.data;
        for (auto& n:query.nodes) host.nodes.push_back(std::move(n));
        return base;
    }
    // Reuse the decoded substring and its original byte offsets. Escapes
    // in the enclosing source must not be decoded a second time.
    void filters(const Literal& lit,const std::vector<documents::FilterPattern>& spans,Id parent) {
        if (parent==missing) return;
        for (const auto& span:spans) {
            if (!budget || attempts>=512) break;
            ++attempts;
            Literal pattern{};
            pattern.start=lit.offsets.at(span.begin-1);
            pattern.end=lit.offsets.at(span.end+1);
            pattern.value=lit.value.substr(span.begin,span.end-span.begin);
            pattern.offsets.assign(lit.offsets.begin()+span.begin,lit.offsets.begin()+span.end+1);
            View dialect=provider=="native-csharp"?"dotnet":"javascript";
            auto facts=documents::regex_pattern({"Regex",pattern.value},dialect,span.flags,true);
            append_query(pattern,std::move(facts),"Regex",parent);
        }
    }
public:
    Collector(const File& source,View language,Facts& facts):file(source),host(facts),provider(language) {}
    // Explicit regex evidence takes precedence over query-shaped text.
    // A malformed pattern must not fall through to another language.
    void scan(const Literal& lit) {
        if (!budget || attempts>=512 || lit.value.size()>16384) return;
        try {
            auto use=regex_use(file.text,provider,lit);
            if (!use.dialect.empty()) {
                ++attempts;
                auto facts=documents::regex_pattern({"Regex",lit.value},use.dialect,use.flags,true);
                append_query(lit,std::move(facts),"Regex");
                return;
            }
            if (use.suppressed || lit.regex || !complete_literal(file.text,provider,lit)) return;
            // Ignore intervening comments while identifying the receiver.
            // A recognized data argument must not re-enter legacy path inference.
            auto size=std::min<size_t>(lit.previous,256);
            auto prefix=View(file.text).substr(lit.previous-size,size);
            auto match=fragments::detect(lit.value,prefix);
            if (match.skip_host) return;

            auto language=match.language;
            auto mode=Dialect::none;
            if (language=="xpath") mode=Dialect::xpath;
            else if (language=="xquery") mode=Dialect::xquery;
            else if (language=="jsonpath") mode=Dialect::json;
            else if (!match.score) {
                // Legacy selectors include empty Json.NET paths and a local
                // variable immediately passed to a known query consumer.
                if (!query_host(provider)) return;
                mode=classify(file.text,lit);
                if (mode==Dialect::none) return;
            }
            ++attempts;
            if (language=="regex") {
                auto facts=documents::regex_pattern({"Regex",lit.value},regex_dialect(provider),{},true);
                append_query(lit,std::move(facts),"Regex");
                return;
            }
            if (mode==Dialect::none) {
                append_query(lit,parse_fragment(language,lit.value),language);
                return;
            }
            if (mode==Dialect::json) {
                std::vector<documents::FilterPattern> spans;
                File input{"JSONPath",trim(lit.value).empty()?"$":lit.value};
                auto query=documents::json_path(input,spans);
                Id parent=append_query(lit,std::move(query),input.path);
                filters(lit,spans,parent);
            } else {
                bool xquery=mode==Dialect::xquery;
                File input{xquery?"XQuery":"XPath",lit.value};
                append_query(lit,documents::embedded_xml(input,xquery),input.path);
            }
        } catch (const Invalid&) {
            // Unmappable decoded characters provide no reliable evidence.
        }
    }
};
}

void append(const File& file,std::string_view language,Facts& facts) {
    if (facts.errors || (!query_host(language) && language!="native-go" && language!="native-rust")) return;
    bool js=language=="native-javascript" || language=="native-typescript";
    if (file.text.find_first_of(js?"'\"`/":"'\"`")==View::npos) return;
    Collector collector(file,language,facts);
    PythonLiterals python(file.text);
    literals(file.text,language,[&](const Literal& lit) {
        if (language!="native-python") collector.scan(lit);
        else if (auto combined=python.accept(lit)) collector.scan(*combined);
    });
}
}
