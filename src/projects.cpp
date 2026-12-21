#include "projects_cmake.hpp"
#include "projects_gradle.hpp"
#include "projects_json.hpp"
#include "projects_msbuild.hpp"

namespace ct {
// Dispatch only named build descriptions. Generic XML and JSON remain data.
std::string project_provider(std::string_view path) {
    auto name=path.substr(path.find_last_of("/\\")+1);
    if (name=="CMakeLists.txt" || name.ends_with(".cmake")) return "native-cmake";
    if (name.ends_with(".csproj") || name.ends_with(".vcxproj") || name.ends_with(".props") ||
        name.ends_with(".targets")) return "native-msbuild";
    if (name.ends_with(".gradle") || name.ends_with(".gradle.kts")) return "native-gradle";
    if (name.starts_with("tsconfig") && name.ends_with(".json")) return "native-tsconfig";
    return {};
}

// Parse a single stream frame. Malformed documents contribute no partial facts.
// A recognized provider remains available for the file's project node.
Project scan_project(const File& file) {
    using namespace projects;
    Project result;
    result.provider=project_provider(file.path);
    if (result.provider.empty()) return result;
    auto normalized=path(".",file.path);
    if (normalized.empty()) return result;
    View text=file.text;
    if (text.starts_with("\xef\xbb\xbf")) text.remove_prefix(3);
    auto slash=normalized.rfind('/');
    auto name=View(normalized).substr(slash+1);
    Output out{result,slash==View::npos ? "." : normalized.substr(0,slash)};
    try {
        if (result.provider=="native-cmake") cmake(out,text,name=="CMakeLists.txt");
        else if (result.provider=="native-msbuild") {
            auto assembly_default=name.ends_with(".csproj") ? name.substr(0,name.size()-7) : View{};
            msbuild(out,text,name.ends_with("proj"),assembly_default);
        }
        else if (result.provider=="native-gradle") gradle(out,text,name=="settings.gradle" || name=="settings.gradle.kts");
        else Config(out,text).scan();
    } catch (const Invalid&) {
        Project empty;
        empty.provider=std::move(result.provider);
        empty.assemblyUncertain=name.ends_with(".csproj");
        return empty;
    }
    return result;
}
}
