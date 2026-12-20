#pragma once
#include "projects_common.hpp"

namespace ct::projects {
// Skip bracket comments and bracket arguments together with embedded syntax.
inline bool bracket(View& input) {
    if (!input.starts_with('[')) return false;
    size_t n=1;
    while (n<input.size() && input[n]=='=') ++n;
    if (n==input.size() || input[n]!='[') return false;
    if (n>64) throw Invalid{};
    input.remove_prefix(n+1);
    through(input,"]"+std::string(n-1,'=')+"]");
    return true;
}

// Whitespace and comments are valid both between commands and between arguments.
inline void cmake_space(View& input) {
    while (!input.empty()) {
        if (space(input.front())) input.remove_prefix(1);
        else if (input.starts_with('#')) {
            input.remove_prefix(1);
            if (!bracket(input)) input.remove_prefix(std::min(input.find('\n'),input.size()));
        } else break;
    }
}

// Ignore arguments requiring evaluation, including escaped or compound quoted strings.
inline View argument(View& input) {
    if (bracket(input)) return {};
    auto original=input;
    bool quoted=false,escaped=false;
    while (!input.empty()) {
        char c=input.front();
        if (!quoted && (space(c) || c=='(' || c==')' || c=='#')) break;
        input.remove_prefix(1);
        if (c=='"') quoted=!quoted;
        if (c=='\\' && !input.empty()) {
            escaped=true;
            input.remove_prefix(1);
        }
    }
    if (quoted) throw Invalid{};
    if (escaped) return {};
    auto arg=original.substr(0,original.size()-input.size());
    if (arg.size()>=2 && arg.front()=='"' && arg.back()=='"') arg=arg.substr(1,arg.size()-2);
    if (arg.find('"')!=View::npos || arg.find("$<")!=View::npos) return {};
    return arg;
}

// CMake's current list directory is known for each file. A script imported
// from another directory cannot infer its caller's current source directory.
inline View local_path(View arg,bool list) {
    for (View prefix:{View("${CMAKE_CURRENT_LIST_DIR}"),View("${CMAKE_CURRENT_SOURCE_DIR}")}) {
        if (!arg.starts_with(prefix)) continue;
        if (!list && prefix=="${CMAKE_CURRENT_SOURCE_DIR}") return {};
        arg.remove_prefix(prefix.size());
        if (arg.empty()) return ".";
        if (!arg.starts_with('/')) return {};
        arg.remove_prefix(1);
    }
    return arg;
}

// Interpret only commands whose literal arguments name files or compiler flags.
inline void cmake_command(Output& out,View command,const std::vector<View>& args,bool list) {
    if (args.empty()) return;
    if (command=="include" || command=="add_subdirectory") {
        auto name=local_path(args.front(),list);
        if (command=="include") {
            if (name.ends_with(".cmake")) out.reference(name);
        } else if (literal(name)) out.reference(std::string(name)+"/CMakeLists.txt");
        return;
    }
    bool defines=command=="target_compile_definitions" || command=="add_compile_definitions";
    bool flags=command=="add_definitions" || command=="add_compile_options" || command=="target_compile_options";
    bool dirs=command=="include_directories" || command=="target_include_directories";
    bool files=command=="target_sources" || command=="add_library" || command=="add_executable";
    if (!defines && !flags && !dirs && !files) return;
    for (size_t i=(command.starts_with("target_") || files);i<args.size();++i) {
        auto arg=args[i];
        if (arg=="FILE_SET") return;
        if (arg=="PUBLIC" || arg=="PRIVATE" || arg=="INTERFACE" || arg=="BEFORE" || arg=="AFTER" || arg=="SYSTEM")
            continue;
        // Never split a dynamic list. A semicolon can occur in a generator expression.
        auto resolved=local_path(arg,list);
        if (resolved.empty() || resolved.find('$')!=View::npos) continue;
        parts(arg,";",[&](View value) {
            if (defines || flags) {
                if (flags && (value.starts_with("-I") || value.starts_with("/I"))) {
                    out.include(local_path(value.substr(2),list));
                    return;
                }
                if (value.starts_with("-D") || value.starts_with("/D")) value.remove_prefix(2);
                else if (flags) return;
                out.define(value);
            } else {
                auto name=local_path(value,list);
                if (dirs) out.include(name);
                else if (name.find('.')!=View::npos) out.source(name);
            }
        });
    }
}

// Parse balanced commands and skip entire unevaluated control-flow regions.
inline void cmake(Output& out,View input,bool list) {
    std::vector<std::string> blocks;
    std::vector<View> args;
    while (true) {
        cmake_space(input);
        if (input.empty()) break;
        size_t n=0;
        while (n<input.size() && word(input[n])) ++n;
        if (!n || n>256) throw Invalid{};
        auto command=lower(input.substr(0,n));
        input.remove_prefix(n);
        cmake_space(input);
        if (!input.starts_with('(')) throw Invalid{};
        input.remove_prefix(1);
        size_t depth=1;
        args.clear();
        bool nested=false;
        while (depth) {
            cmake_space(input);
            if (input.empty()) throw Invalid{};
            if (input.front()=='(') {
                nested=true;
                if (++depth>max_depth) throw Invalid{};
                input.remove_prefix(1);
            } else if (input.front()==')') {
                --depth;
                input.remove_prefix(1);
            } else {
                if (args.size()>=131072) throw Invalid{};
                args.push_back(argument(input));
            }
        }
        if (command=="if" || command=="foreach" || command=="while" || command=="macro" ||
            command=="function" || command=="block") {
            if (blocks.size()>=max_depth) throw Invalid{};
            blocks.push_back("end"+command);
        } else if (!blocks.empty() && command==blocks.back()) blocks.pop_back();
        else if (blocks.empty() && !nested) cmake_command(out,command,args,list);
    }
    if (!blocks.empty()) throw Invalid{};
}
}
