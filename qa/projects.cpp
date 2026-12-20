// Exercise project parsing in isolation. No project files or build tools needed.
#include "projects.hpp"
#include <stdexcept>

namespace {
using ct::Project;
using ct::scan_project;

// Check the exact ordered output, including the absence of extra paths or flags.
void check(const ct::File& file,const Project& expected) {
    auto actual=scan_project(file);
    if (actual.provider!=expected.provider || actual.defines!=expected.defines ||
        actual.includes!=expected.includes || actual.sources!=expected.sources ||
        actual.references!=expected.references || actual.aliases!=expected.aliases)
        throw std::runtime_error("unexpected project facts for "+file.path);
}

// Test CMake lists, target visibility, comments, scripts and conditional code.
void cmake() {
    check({"src/CMakeLists.txt",R"cm(
        #[=[add_definitions(-DHIDDEN)]=]
        message("add_definitions(-DBOGUS)")
        if(WIN32)
          add_definitions(-DWINDOWS)
        else()
          add_definitions(-DOTHER)
        endif()
        function(unused)
          add_compile_definitions(LOCAL)
        endfunction()
        ADD_LIBRARY(core STATIC main.cc "${CMAKE_CURRENT_SOURCE_DIR}/lib x.cc")
        target_sources(core PRIVATE ../shared/common.h ${unknown}/foo.cc)
        target_compile_definitions(core PUBLIC PUBLIC_API PRIVATE VALUE=42 BAD=x+1 BAD2=${SHELL})
        add_compile_definitions("ON=1;OFF=0" "$<$<CONFIG:Debug>:DEBUG;SECRET>")
        add_definitions(-DHEX=0x10 -DWIDE -Wall)
        include_directories(SYSTEM ../ . "${CMAKE_CURRENT_LIST_DIR}/include dir")
        target_include_directories(core BEFORE PRIVATE ../ ./include ../../unsafe)
        target_compile_options(core PRIVATE -Idetail)
        include(../opts.cmake OPTIONAL)
        add_subdirectory(lib)
        add_subdirectory(../../outside)
    )cm"}, {"native-cmake",{"PUBLIC_API","VALUE=42","ON=1","OFF=0","HEX=0x10","WIDE"},
          {".","src","src/include dir","src/include","src/detail"},{"src/main.cc","src/lib x.cc","shared/common.h"},
          {"opts.cmake","src/lib/CMakeLists.txt"},{}});
    check({"lib/flags.cmake",R"(include_directories("${CMAKE_CURRENT_LIST_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}"))"},
          {"native-cmake",{},{"lib"},{},{},{}});
    check({"CMakeLists.txt","add_definitions(-DGOOD) include("},{"native-cmake",{},{},{},{},{}});
}

// Test namespaced xbuild, slash normalization, per-file flags and import limits.
void msbuild() {
    check({"app/a.csproj",R"xml(<?xml version="1.0"?>
      <Project xmlns="http://schemas.microsoft.com/developer/msbuild/2003">
        <PropertyGroup><DefineConstants>$(DefineConstants);TRACE, PORTABLE</DefineConstants></PropertyGroup>
        <PropertyGroup Condition="'$(Configuration)' == 'Debug'"><DefineConstants>DEBUG</DefineConstants></PropertyGroup>
        <PropertyGroup><DefineConstants>$([System.String]::Copy('A;SECRET;B'))</DefineConstants></PropertyGroup>
        <ItemGroup>
          <Compile Include="Main.cs;..\shared\Shared.cs"/>
          <Compile Include="..\..\outside.cs"/>
          <Compile Include="src\*.cs"/>
          <Compile Include="src.cs" Exclude="src.cs"/>
          <Compile Include="$([System.String]::Copy('a;secret.cs;b'))"/>
          <Compile Include="Other.cs" Condition="Exists('Other.cs')"/>
          <ProjectReference Include="..\lib\lib.csproj"><Name>Lib</Name></ProjectReference>
        </ItemGroup>
        <Import Project="$(ProjectDir)opts.props"/>
        <Import Project="$(MSBuildBinPath)\Microsoft.CSharp.targets"/>
        <!-- <Import Project="private.targets" /> -->
        <Target Name="Compile"><ItemGroup><Compile Include="task.cs"/></ItemGroup></Target>
      </Project>)xml"}, {"native-msbuild",{"TRACE","PORTABLE"},{},{"app/Main.cs","shared/Shared.cs"},
                         {"lib/lib.csproj","app/opts.props"},{}});
    check({"c/core.vcxproj",R"xml(<Project>
        <ItemDefinitionGroup><ClCompile>
          <AdditionalIncludeDirectories>$(ProjectDir)inc;..;%(AdditionalIncludeDirectories)</AdditionalIncludeDirectories>
          <PreprocessorDefinitions>API=1;TEST;%(PreprocessorDefinitions)</PreprocessorDefinitions>
        </ClCompile></ItemDefinitionGroup>
        <ItemGroup>
          <ClInclude Include="inc\main.h"/>
          <ClCompile Update="a.cpp"><PreprocessorDefinitions>UPDATED</PreprocessorDefinitions></ClCompile>
          <ClCompile Include="main.cpp"><PreprocessorDefinitions>LOCAL</PreprocessorDefinitions></ClCompile>
        </ItemGroup>
      </Project>)xml"}, {"native-msbuild",{"API=1","TEST"},{"c/inc","."},{"c/inc/main.h","c/main.cpp"},{},{}});
    check({"c/a.props",R"xml(<Project><Import Project="$(MSBuildThisFileDirectory)b.targets"/></Project>)xml"},
          {"native-msbuild",{},{},{},{"c/b.targets"},{}});
    check({"c/b.targets",R"xml(<!DOCTYPE a><Project><Import Project="foreign.props"/></Project>)xml"},
          {"native-msbuild",{},{},{},{},{}});
}

// Test literal Groovy and Kotlin dependency forms and skip executable expressions.
void gradle() {
    check({"settings.gradle","include ':core', 'lib:api', ':bad/../module'\n"},
          {"native-gradle",{},{},{},{"core/build.gradle","core/build.gradle.kts",
           "lib/api/build.gradle","lib/api/build.gradle.kts"},{}});
    check({"app/build.gradle.kts",R"kt(
        apply(from = "../defaults.gradle.kts")
        dependencies {
            implementation(project(":core"))
            api(project(path = ":lib:api"))
            testImplementation(project(":$name"))
            implementation(project(":bad" + suffix))
            if (flag) { implementation(project(":extra")) }
            if (flag)
                implementation(project(":guarded"))
            // implementation(project(":comment"))
        }
        tasks.register("test") { dependencies { implementation(project(":fake")) } }
    )kt"}, {"native-gradle",{},{},{},{"defaults.gradle.kts","core/build.gradle","core/build.gradle.kts",
           "lib/api/build.gradle","lib/api/build.gradle.kts"},{}});
    check({"app/build.gradle",R"(
        apply from: '../../outside.gradle'
        dependencies { implementation project(path: ':api') }
    )"}, {"native-gradle",{},{},{},{"api/build.gradle","api/build.gradle.kts"},{}});
}

// Check baseUrl placed after paths, escaped traversal, nested settings and bad JSONC.
void tsconfig() {
    check({"web/tsconfig.app.json",R"json({
        "compilerOptions": {
          "paths": {"@lib/*":["lib/*","shared/*"], "bad":["\u002e./../../oops"], "π":["\u03c0"]},
          "baseUrl": "./src", // after paths
          "plugins": [{"paths":{"fake":["ignore"]}}],
        },
        /* "files":["not-real.ts"] */
        "files":["main.ts","C:\\abs.ts","/root.ts","https://site"],
        "include":["src/**/*.ts","more.ts"],
        "extends":["../tsconfig.base","package/name"],
        "references":[{"path":"../shared"},{"path":"other/tsconfig.json"}],
    })json"}, {"native-tsconfig",{},{},{"web/main.ts","web/more.ts"},
               {"tsconfig.base.json","shared/tsconfig.json","web/other/tsconfig.json"},
               {{"@lib/*","web/src/lib/*"},{"@lib/*","web/src/shared/*"},{"π","web/src/π"}}});
    check({"tsconfig.json",R"({"compilerOptions":{"baseUrl":"../bad","paths":{"*":["*"]}}})"},
          {"native-tsconfig",{},{},{},{},{}});
    check({"tsconfig.json",R"({"files":["f.ts"],"x":broken})"},
          {"native-tsconfig",{},{},{},{},{}});
    check({"tsconfig.json","{\"files\":[\"a.ts\"],\"x\":"+std::string(20000,'[')},
          {"native-tsconfig",{},{},{},{},{}});
    check({"nottsconfig.json",R"({"files":["f.ts"]})"},{});
}
}

int main() {
    cmake();
    msbuild();
    gradle();
    tsconfig();
}
