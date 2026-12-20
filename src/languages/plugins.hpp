#pragma once
#include "grammar_hints.hpp"
#include <fstream>
#include "languages/registry.hpp"
#include <dlfcn.h>
#include <filesystem>
#include <memory>
#include <vector>

namespace ct::cli {
// Explicit CLI arguments are the only source of executable paths. Converting
// to an absolute path prevents a bare name from triggering a loader search.
class Plugins {
    using Handle=std::unique_ptr<void,decltype(&dlclose)>;
    std::vector<Handle> handles;
    Languages languages;
public:
    // Read a user-selected grammar as bounded text. Never load target code.
    static File source(const std::filesystem::path& path) {
        if (!std::filesystem::is_regular_file(path)) throw std::invalid_argument("expected grammar file");
        auto length=std::filesystem::file_size(path);
        if (!length || length>(8u<<20)) throw std::invalid_argument("grammar too large or empty");
        std::ifstream input(path,std::ios::binary);
        File file{path.filename().string(),std::string(length,'\0')};
        if (!input.read(file.text.data(),length) || input.peek()!=std::ifstream::traits_type::eof())
            throw std::invalid_argument("cannot read grammar");
        return file;
    }
    const Languages* guide(std::string_view argument) {
        auto eq=argument.find('=');
        if (eq==argument.npos) throw std::invalid_argument("expected --grammar .suffix=FILE");
        languages.guide(argument.substr(0,eq),source(argument.substr(eq+1)));
        return languages.active();
    }

    // Prefer the extended sink. Check the declared version before invoking
    // any parser so a legacy host and plugin cannot disagree on its size.
    const Languages* load(const std::filesystem::path& path) {
        if (path.empty()) throw std::invalid_argument("missing plugin path");
        auto absolute=std::filesystem::absolute(path);
        Handle handle(dlopen(absolute.c_str(),RTLD_NOW|RTLD_LOCAL),dlclose);
        if (!handle) throw std::invalid_argument("cannot load language plugin: "+path.string());
        auto get=reinterpret_cast<ct_language_entry>(dlsym(handle.get(),"ct_get_language_v2"));
        bool v2=get!=nullptr;
        if (!v2) get=reinterpret_cast<ct_language_entry>(dlsym(handle.get(),"ct_get_language_v1"));
        auto descriptor=get?get():nullptr;
        if (!descriptor || v2!=bool(descriptor->size & CT_LANGUAGE_V2))
            throw std::invalid_argument("missing or mismatched language entry point");
        languages.add(*descriptor);
        handles.push_back(std::move(handle));
        return languages.active();
    }
};
}
