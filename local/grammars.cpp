#include "syntax.hpp"
#include "facts.hpp"
#include <dlfcn.h>
#include <map>

#ifndef CT_LITE
extern "C" {
const TSLanguage *tree_sitter_yaml();
const TSLanguage *tree_sitter_toml();
const TSLanguage *tree_sitter_markdown();
const TSLanguage *tree_sitter_objc();
const TSLanguage *tree_sitter_helm();
const TSLanguage *tree_sitter_metal();
const TSLanguage *tree_sitter_c();
const TSLanguage *tree_sitter_cpp();
const TSLanguage *tree_sitter_c_sharp();
const TSLanguage *tree_sitter_java();
const TSLanguage *tree_sitter_javascript();
const TSLanguage *tree_sitter_typescript();
const TSLanguage *tree_sitter_tsx();
const TSLanguage *tree_sitter_python();
}

#endif

namespace ct::local {
namespace {
using Factory=const TSLanguage*(*)();
#ifdef CT_LITE
std::map<Text,Factory> factories;
// A missing grammar keeps the native scanner active for this file.
const TSLanguage* dynamic(Text symbol) {
    auto it=factories.find(symbol);
    return it==factories.end()?nullptr:it->second();
}
#define GRAMMAR(name) dynamic(#name)
#else
#define GRAMMAR(name) name()
#endif
}

// Load only explicitly supplied native code. Never probe the source tree.
// Handles stay live until process exit, after all cached trees are destroyed.
void load_pack(const fs::path& path) {
#ifdef CT_LITE
    if (!fs::is_regular_file(path)) throw std::invalid_argument("expected a grammar library");
    auto handle=dlopen(fs::absolute(path).c_str(),RTLD_NOW|RTLD_LOCAL);
    if (!handle) throw std::runtime_error(dlerror());
    size_t count=0;
    for (Text symbol:{"tree_sitter_c","tree_sitter_cpp","tree_sitter_c_sharp","tree_sitter_java",
                      "tree_sitter_javascript","tree_sitter_typescript","tree_sitter_tsx","tree_sitter_python",
                      "tree_sitter_yaml","tree_sitter_toml","tree_sitter_markdown","tree_sitter_helm",
                      "tree_sitter_objc","tree_sitter_metal"}) {
        auto factory=reinterpret_cast<Factory>(dlsym(handle,symbol.data()));
        if (!factory) continue;
        auto lang=factory();
        if (!lang) throw std::runtime_error("empty grammar");
        auto abi=ts_language_abi_version(lang);
        if (abi<TREE_SITTER_MIN_COMPATIBLE_LANGUAGE_VERSION || abi>TREE_SITTER_LANGUAGE_VERSION)
            throw std::runtime_error("grammar ABI mismatch");
        if (!factories.emplace(symbol,factory).second)
            throw std::invalid_argument("duplicate grammar: "+std::string(symbol));
        ++count;
    }
    if (!count) throw std::invalid_argument("no supported grammar in pack");
#else
    (void)path;
    throw std::invalid_argument("use code-tree-local-lite for external grammar packs");
#endif
}

// Reuse the native language selection, including its treatment of header files.
const TSLanguage* grammar(const File& file) {
    Text path=file.path;
    if (objective_c(file)) return GRAMMAR(tree_sitter_objc);
    auto kind=provider(path);
    if (kind=="native-yaml") return GRAMMAR(tree_sitter_yaml);
    if (kind=="native-toml") return GRAMMAR(tree_sitter_toml);
    if (kind=="native-markdown") return GRAMMAR(tree_sitter_markdown);
    if (kind=="native-helm") return GRAMMAR(tree_sitter_helm);
    if (kind=="native-metal") return GRAMMAR(tree_sitter_metal);
    if (kind=="native-c") return GRAMMAR(tree_sitter_c);
    if (kind=="native-cpp") return GRAMMAR(tree_sitter_cpp);
    if (kind=="native-csharp") return GRAMMAR(tree_sitter_c_sharp);
    if (kind=="native-java") return GRAMMAR(tree_sitter_java);
    if (kind=="native-javascript") return GRAMMAR(tree_sitter_javascript);
    if (kind=="native-python") return GRAMMAR(tree_sitter_python);
    if (kind=="native-typescript") return path.ends_with(".tsx")?GRAMMAR(tree_sitter_tsx):GRAMMAR(tree_sitter_typescript);
    return nullptr;
}
}
