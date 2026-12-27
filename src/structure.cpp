#include "structure.hpp"
#include "jumps.hpp"
#include "scripts_lexer.hpp"
#include "python_lexer.hpp"
#include "modern_lexer.hpp"

namespace ct::structure {
Tree::Tree(const File& input,Facts& output,uint32_t mask):
    file(input),facts(output),blocks(mask),edges(input,output) {
    for (Id i=0;i<facts.nodes.size();++i) {
        auto& n=facts.nodes[i];
        locations.emplace(key({n.line,n.column}),i);
        owners.push_back(i);
    }
}

// Identify function and class declarations using the native UTF-16 anchor.
// Resource observations and fields cannot own the rest of a method.
Id Tree::declaration(Point p) const {
    auto found=locations.find(key(p));
    if (found==locations.end()) return module;
    auto& n=facts.nodes[found->second];
    Text kind=n.kind;
    if (kind=="function" || kind=="method" || kind=="constructor" || kind=="class" ||
        kind=="struct" || kind=="interface" || kind=="record" || kind=="enum" ||
        kind=="trait" || kind=="type" || kind.starts_with("syntax:")) return found->second;
    return module;
}

// A lexical lambda already has a call-site owner at this UTF-16 anchor.
Id Tree::callback(Point p) const {
    auto hit=locations.find(key(p));
    if (hit==locations.end() || facts.nodes[hit->second].kind!="lambda") return module;
    return hit->second;
}

// Link existing native declarations into the outline. The module resolver
// already links syntax-only declarations and add() links recovered ones.
void Tree::attach(Id parent,Id child) {
    const auto& n=facts.nodes.at(child);
    if (child==parent || n.provider=="tree-sitter" || n.provider=="native-structure") return;
    size_t charge=96+n.name.size();
    if (charge>limit) throw Exhausted{};
    limit-=charge;
    edges.link(parent,child,{n.line,n.column},n.name,"contains");
}

// Charge local control edges to the same per-file budget as the tree.
// These edges bypass the global call resolver.
void Tree::transfer(Id from,Id to,Point at,Text name,Text relation) {
    size_t charge=96+name.size()+relation.size();
    if (charge>limit) throw Exhausted{};
    limit-=charge;
    edges.link(from,to,at,name,relation);
}

// Hidden regions still delimit nested statements. Keep the previous owner on
// the lexical stack so visible children can link directly to it.
Id Tree::statement(Id parent,Point at,Text kind) {
    uint32_t group=CT_BLOCK_LOOPS;
    if (kind=="if" || kind=="elif" || kind=="else") group=CT_BLOCK_BRANCHES;
    else if (kind=="lambda") {
        group=CT_BLOCK_LAMBDAS;
        // JS/TS callbacks with call sites already have a lexical caller at
        // this anchor. Reuse it so the outline and calls agree on ownership.
        auto child=callback(at);
        if (enabled(group) && child!=module) {
            attach(parent,child);
            return child;
        }
    }
    return enabled(group)?add(parent,at,kind):parent;
}

// Avoid embedding expressions in the snapshot. Anchor signatures in the
// nearest declaration rather than repeatedly copying the entire ancestry.
Id Tree::add(Id parent,Point at,Text kind,Text name) {
    if (locations.contains(key(at))) return parent;
    if (name.empty()) name=kind;
    Id owner=parent==module?module:owners.at(parent);
    Text scope=owner==module?Text{}:Text(facts.nodes.at(owner).signature);
    size_t charge=384+file.path.size()+scope.size()+2*name.size()+2*kind.size();
    if (charge>limit) throw Exhausted{};
    limit-=charge;
    auto category="structure:"+std::string(kind);
    auto signature=std::string(scope)+"/"+category+"/"+std::string(name);
    Id id=Id(facts.nodes.size());
    facts.nodes.push_back({file.path,at.line,at.column,std::string(name),category,signature,"native-structure"});
    locations.emplace(key(at),id);
    owners.push_back(kind=="function" || kind=="class"?id:owner);
    edges.link(parent,id,at,name,"contains");
    return id;
}
}

namespace ct {
// Use the same structural rules in a stream and in local Tree-sitter
// sessions. A failed optional pass must leave all ordinary facts intact.
void structure_tree(const File& file,std::string_view language,const std::vector<std::string>& defines,
                    Facts& facts,uint32_t blocks) {
    if (!blocks) return;
    size_t initial=facts.nodes.size();
    try {
        if (language=="native-python") {
            structure::Tree tree(file,facts,blocks);
            structure::python(file,tree);
            tree.finish();
        } else if (language=="native-vbnet" || language=="native-vba") {
            if (!(blocks&CT_BLOCK_LOOPS)) return;
            structure::Tree tree(file,facts,blocks);
            structure::basic_jumps(file,language,tree);
            tree.finish();
        } else structure::braces(file,language,defines,facts,blocks);
        return;
    } catch (const structure::Exhausted&) {
        // Reject the entire over-budget outline, never publish a partial tree.
    } catch (const py::InvalidSource&) {
    } catch (const extra::Invalid&) {
    } catch (const scripts::Invalid&) {
    } catch (const modern::Invalid&) {
    } catch (const std::invalid_argument&) {
    }
    facts.nodes.resize(initial);
}
}
