#pragma once
#include "model.hpp"
#include <string_view>
#include <utility>
namespace ct {
// Only static facts survive a project frame. Paths are relative to the input root.
struct Project {
    std::string provider;
    std::vector<std::string> defines, includes, sources, references;
    std::vector<std::pair<std::string,std::string>> aliases;
    std::string assembly={};
    bool assemblyUncertain=false;
};
std::string project_provider(std::string_view path);
Project scan_project(const File& file);
std::string resolve_alias(const Project& project,std::string_view specifier);
}
