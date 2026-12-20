#include "solc.hpp"
#include "operations.hpp"
#include "archive/io.hpp"
#include "symbol_index.hpp"
#include "json.hpp"
#include "source_locations.hpp"
#include <unordered_set>

namespace ct::solc {
namespace {
using symbols::Pos;
using String=std::string;
[[noreturn]] void bad() { throw std::invalid_argument("inconsistent Solidity sources or AST"); }

// Byte offsets are relative to the compiler input, including CRLF and UTF-8.
// Check the source ID before converting a range to Code Tree coordinates.
struct Source {
    Text path,code;
    Id index;
    const Value& ast;
    symbols::Locations locations;

    Text slice(Text src) const {
        Id parts[3];
        for (int i=0;i<3;++i) {
            if (src.empty()) bad();
            auto result=std::from_chars(src.data(),src.data()+src.size(),parts[i]);
            if (result.ec!=std::errc{}) bad();
            src.remove_prefix(size_t(result.ptr-src.data()));
            if (i!=2) {
                if (!src.starts_with(':')) bad();
                src.remove_prefix(1);
            }
        }
        if (!src.empty() || parts[2]!=index || parts[0]>code.size() || parts[1]>code.size()-parts[0]) bad();
        return code.substr(parts[0],parts[1]);
    }
    Pos position(Text span) const {
        if (span.empty() || (static_cast<unsigned char>(span[0])&192)==128) bad();
        return locations(span);
    }
};

// Retain parameter types for overloads without retaining bodies or literals.
String signature(Text name,const Value& item) {
    String result(name);
    const auto& params=item["parameters"]["parameters"];
    if (params.kind!='[') return result;
    result+='(';
    for (const auto& p:params.items) {
        auto type=p["typeDescriptions"].str("typeString");
        if (result.size()+type.size()>8192) bad();
        if (result.back()!='(') result+=',';
        result+=type.empty()?"?":type;
    }
    return result+")";
}

Text declaration(const Value& v,Text parent) {
    Text type=v.str("nodeType");
    if (type=="SourceUnit") return "module";
    if (type=="ContractDefinition") return v.str("contractKind");
    if (type=="FunctionDefinition") return v.str("kind")=="freeFunction"?"function":v.str("kind");
    if (type=="ModifierDefinition") return "modifier";
    if (type=="EventDefinition") return "event";
    if (type=="ErrorDefinition") return "error";
    if (type=="StructDefinition") return "struct";
    if (type=="EnumDefinition") return "enum";
    if (type=="EnumValue") return "enum-value";
    if (type=="UserDefinedValueTypeDefinition") return "type";
    if (type=="VariableDeclaration") {
        if (v["stateVariable"].text=="true") return "state-variable";
        if (parent=="StructDefinition") return "field";
        if (parent=="SourceUnit") return "constant";
    }
    return {};
}

enum class Role { read, write, update, call, base, modifier, create };

// Pass the access mode only to the storage base. For balances[key] = x,
// both key and x are reads. Compound assignments also read the old value.
Role child_role(const Value& v,Text key,Role role) {
    auto type=v.str("nodeType"),op=v.str("operator");
    if (type=="InheritanceSpecifier" && key=="baseName") return Role::base;
    if (type=="ModifierInvocation" && key=="modifierName") return Role::modifier;
    if (type=="NewExpression" && key=="typeName") return Role::create;
    if (type=="Assignment" && key=="leftHandSide") return op=="="?Role::write:Role::update;
    if (type=="UnaryOperation" && key=="subExpression") {
        if (op=="delete") return Role::write;
        if (op=="++" || op=="--") return Role::update;
    }
    if (type=="FunctionCall" && key=="expression") return Role::call;
    if (type=="FunctionCallOptions" && key=="expression") return role;
    if (type=="MemberAccess" && key=="expression" && role==Role::call &&
        (v.str("memberName")=="push" || v.str("memberName")=="pop") &&
        v["referencedDeclaration"].number()==unknown) return Role::update;
    if (type=="UserDefinedTypeName" && key=="pathNode") return role;
    if (role==Role::write || role==Role::update) {
        if ((type=="IndexAccess" && key=="baseExpression") ||
            (type=="MemberAccess" && key=="expression") ||
            (type=="TupleExpression" && key=="components")) return role;
    }
    return Role::read;
}

class Importer {
    Graph graph;
    std::unordered_map<Id,Id> ids;
    std::unordered_set<Id> seen;
    struct Address { const Source* file; const Value* value; Id owner,node=unknown; };
    std::unordered_map<Id,Address> addresses;
    size_t left=256u<<20;

    void charge(size_t size) {
        if (size>left) bad();
        left-=size;
    }
    void link(Id from,Id to,Pos site,Text relation) {
        const auto& name=graph.nodes.at(to).name;
        charge(96+name.size());
        graph.edges.push_back({from,to,{site.line,site.column,name,String(relation)}});
    }

    // Phase one registers every file before resolving references. Local
    // variables and parameters deliberately have no public storage identity.
    void declare(const Source& src,const Value& v,Id parent=unknown,Text enclosing={}) {
        auto type=v.str("nodeType");
        if (!type.empty()) {
            auto id=v["id"].number();
            if (id!=unknown && !seen.insert(id).second) bad();
            auto kind=declaration(v,enclosing);
            if (kind.empty() && type=="VariableDeclaration" && parent!=unknown && id!=unknown) {
                auto declared=v["typeDescriptions"].str("typeString");
                if (declared=="address" || declared=="address payable" || declared.starts_with("contract ")) {
                    charge(96);
                    addresses.emplace(id,Address{&src,&v,parent});
                }
            }
            enclosing=type;
            if (!kind.empty()) {
                Text name=v.str("name");
                Pos p{1,1};
                if (kind=="module") name=src.path;
                else {
                    auto range=src.slice(v.str("src"));
                    if (name.empty()) {
                        if (kind!="constructor" && kind!="fallback" && kind!="receive") bad();
                        name=kind;
                        if (!range.starts_with(name)) bad();
                        p=src.position(range);
                    } else {
                        auto loc=src.slice(v.str("nameLocation"));
                        if (loc!=name || loc.data()<range.data() ||
                            loc.data()+loc.size()>range.data()+range.size()) bad();
                        p=src.position(loc);
                    }
                }
                if (name.empty() || name.size()>4096 || id==unknown || kind.size()>64) bad();
                Id ordinal=Id(graph.nodes.size());
                ids.emplace(id,ordinal);
                auto sig=signature(name,v);
                charge(256+src.path.size()+name.size()+sig.size());
                graph.nodes.push_back({String(src.path),p.line,p.column,String(name),String(kind),
                                       std::move(sig),"solc-ast"});
                if (parent!=unknown) link(parent,ordinal,p,"contains");
                parent=ordinal;
            }
        }
        for (const auto& child:v.items) declare(src,child,parent,enclosing);
    }

    // Materialize a local address binding only at an observed low-level
    // call. Its identity is the declaration, not the address at runtime.
    Id address_target(const Source& src,Id declaration) {
        if (auto it=ids.find(declaration);it!=ids.end()) return it->second;
        auto it=addresses.find(declaration);
        if (it==addresses.end() || it->second.file!=&src) return unknown;
        auto& address=it->second;
        if (address.node!=unknown) return address.node;
        auto& v=*address.value;
        auto name=v.str("name");
        if (name.empty() || name.size()>4096) return unknown;
        auto span=src.slice(v.str("nameLocation"));
        if (span!=name) bad();
        auto p=src.position(span);
        charge(256+src.path.size()+name.size()*2);
        address.node=Id(graph.nodes.size());
        graph.nodes.push_back({String(src.path),p.line,p.column,String(name),"address-target",
                               String(name),"solc-ast"});
        link(address.owner,address.node,p,"contains");
        return address.node;
    }

    // Builtin address operations have no referenced method declaration.
    // A user-defined function named delegatecall is still an ordinary call.
    void low_level(const Source& src,const Value& v,Id owner) {
        auto op=v.str("memberName");
        auto relation=solidity::operation(op);
        const auto& base=v["expression"];
        auto type=base["typeDescriptions"].str("typeString");
        if (relation.empty() || (type!="address" && type!="address payable") ||
            v["referencedDeclaration"].number()!=unknown) return;
        // address(token) preserves the identity of a contract-typed
        // variable. Other computations do not have a direct binding.
        const auto& args=base["arguments"].items;
        bool conversion=base.str("nodeType")=="FunctionCall" &&
                        base.str("kind")=="typeConversion" && args.size()==1;
        const auto& origin=conversion?args.front():base;
        auto target=address_target(src,origin["referencedDeclaration"].number());
        if (target==unknown) return;
        auto span=src.slice(v.str("src"));
        if (!span.ends_with(op)) bad();
        link(owner,target,src.position(span.substr(span.size()-op.size())),relation);
    }

    // Match the exact source range of a Yul argument against solc's
    // external references. A coincidentally equal local name is insufficient.
    void yul(const Source& src,const Value& v,Id owner,const std::unordered_map<Text,Id>& refs) {
        if (v.str("nodeType")=="YulFunctionCall") {
            const auto& op=v["functionName"];
            auto name=op.str("name");
            auto relation=solidity::operation(name);
            const auto& args=v["arguments"].items;
            if (!relation.empty() && args.size()==(name=="call"?7:6) &&
                args[1].str("nodeType")=="YulIdentifier") {
                auto loc=args[1].str("src");
                auto it=refs.find(loc);
                if (it!=refs.end() && addresses.contains(it->second)) {
                    if (src.slice(loc)!=args[1].str("name") || src.slice(op.str("src"))!=name) bad();
                    auto target=address_target(src,it->second);
                    if (target!=unknown) link(owner,target,src.position(src.slice(op.str("src"))),relation);
                }
            }
        }
        for (const auto& child:v.items)
            if (child.kind=='{' || child.kind=='[') yul(src,child,owner,refs);
    }

    // Follow only compiler IDs. Builtins, external targets, locals and
    // untyped indirect calls never fall back to a same-named declaration.
    void reference(const Source& src,const Value& v,Id owner,Role role) {
        auto type=v.str("nodeType");
        bool imported=type=="ImportDirective";
        if (!imported && type!="Identifier" && type!="IdentifierPath" && type!="MemberAccess" &&
            !(type=="UserDefinedTypeName" && !v["pathNode"].kind)) return;
        auto it=ids.find(v[imported?"sourceUnit":"referencedDeclaration"].number());
        if (it==ids.end()) return;
        Id target=it->second;
        auto span=src.slice(v.str("src"));
        if (type=="MemberAccess") {
            auto loc=v.str("memberLocation"),name=v.str("memberName");
            if (!loc.empty() && loc!="-1:-1:-1") span=src.slice(loc);
            else if (!name.empty() && span.ends_with(name)) span=span.substr(span.size()-name.size());
            if (span!=name) bad();
        } else if (type=="Identifier" && span!=v.str("name")) bad();
        auto p=src.position(span);
        auto& kind=graph.nodes[target].kind;
        Text relation="uses";
        if (imported) relation="imports";
        else if (role==Role::base) relation="inherits";
        else if (role==Role::modifier) relation=kind=="modifier"?"applies_modifier":"calls";
        else if (role==Role::create) relation="creates";
        else if (kind=="state-variable" || kind=="field" || kind=="constant") {
            if (role==Role::update) link(owner,target,p,"reads");
            relation=role==Role::write || role==Role::update?"writes":"reads";
        } else if (role==Role::call) {
            if (kind=="event") relation="emits";
            else if (kind=="error") relation="reverts";
            else if (kind=="function") relation="calls";
        }
        link(owner,target,p,relation);
    }

    // Phase two keeps the innermost declaration as owner of all nested sites.
    void bind(const Source& src,const Value& v,Id owner=unknown,Role role=Role::read) {
        if (v.kind!='{' && v.kind!='[') return;
        if (v.kind=='{' && !v.str("nodeType").empty()) {
            auto it=ids.find(v["id"].number());
            if (it!=ids.end()) {
                owner=it->second;
                const auto& n=graph.nodes[owner];
                for (const auto& base:v["baseFunctions"].items) {
                    auto fn=ids.find(base.number());
                    if (fn!=ids.end()) link(owner,fn->second,{n.line,n.column},"overrides");
                }
            }
            // Yul storage offsets and slots identify a declaration, but the
            // reference alone does not establish a storage read or write.
            if (owner!=unknown && v.str("nodeType")=="InlineAssembly") {
                std::unordered_map<Text,Id> refs;
                for (const auto& ref:v["externalReferences"].items) {
                    if (ref["isSlot"].text!="true" && ref["isOffset"].text!="true") {
                        auto [it,unique]=refs.emplace(ref.str("src"),ref["declaration"].number());
                        if (!unique) it->second=unknown;
                    }
                    auto decl=ids.find(ref["declaration"].number());
                    if (decl!=ids.end()) link(owner,decl->second,src.position(src.slice(ref.str("src"))),"uses");
                }
                if (!refs.empty()) yul(src,v["AST"],owner,refs);
            }
            if (owner!=unknown && role==Role::call && v.str("nodeType")=="MemberAccess")
                low_level(src,v,owner);
            if (owner!=unknown) reference(src,v,owner,role);
        }
        for (const auto& child:v.items) {
            if (child.kind!='{' && child.kind!='[') continue;
            auto next=v.kind=='['?role:child_role(v,child.key,role);
            bind(src,child,owner,next);
        }
    }

public:
    // Accept complete, matching Standard JSON source sets. Never open paths
    // embedded in compiler metadata, fetch imports, or run build commands.
    String run(const Value& input,const Value& output,const fs::path& dest) {
        if (input.str("language")!="Solidity") bad();
        for (const auto& error:output["errors"].items)
            if (error.str("severity")=="error") throw std::invalid_argument("solc reported compilation errors");
        std::map<Text,const Value*> sources;
        for (const auto& file:input["sources"].items) sources.emplace(file.key,&file);
        if (input["sources"].kind!='{' || output["sources"].kind!='{') bad();
        if (sources.empty() || sources.size()!=output["sources"].items.size()) bad();
        std::map<Text,Source> files;
        std::set<Id> indices;
        for (const auto& file:output["sources"].items) {
            Text path=file.key;
            auto origin=sources.find(path);
            auto idx=file["id"].number();
            const auto& ast=file["ast"];
            if (origin==sources.end() || !path.ends_with(".sol") || path.starts_with('/') ||
                path.find('\\')!=Text::npos || path.find('\0')!=Text::npos ||
                path.starts_with("./") || path.find("/./")!=Text::npos || path.find("//")!=Text::npos ||
                path.find(':')!=Text::npos ||
                path.starts_with("../") || path.find("/../")!=Text::npos ||
                (*origin->second)["content"].kind!='"' || idx==unknown ||
                !indices.insert(idx).second || ast.str("nodeType")!="SourceUnit" ||
                ast["nodes"].kind!='[') bad();
            Text code=origin->second->str("content");
            auto [it,added]=files.emplace(path,Source{path,code,idx,ast,symbols::Locations(code)});
            if (!added) bad();
            it->second.slice(ast.str("src"));
        }
        for (const auto& [_,src]:files) declare(src,src.ast);
        for (const auto& [_,src]:files) bind(src,src.ast);
        String metadata=R"({"format":"CTG1","semantic":true,"nodes":)"+std::to_string(graph.nodes.size())+
            R"(,"edges":)"+std::to_string(graph.edges.size())+
            R"(,"unresolved":0,"providers":{"solc-ast":{"files":)"+std::to_string(files.size())+
            R"(,"errors":0}}})";
        // Publish the graph and exact-name index together. Compiler snapshots
        // have no native update cache. Any new compiler output replaces the set.
        archive::Stage stage(dest);
        publish(stage.ready(),graph,metadata);
        {
            Snapshot snapshot(stage.ready());
            SymbolWriter names(stage.ready(),{},snapshot,0,0,nullptr);
            names.finish();
        }
        stage.publish(dest);
        return metadata;
    }
};
}

std::string import_ast(const fs::path& input,const fs::path& output,const fs::path& destination) {
    Document first(input);
    if (output.empty()) return Importer{}.run(first.root["input"],first.root["output"],destination);
    Document second(output);
    return Importer{}.run(first.root,second.root,destination);
}
}
