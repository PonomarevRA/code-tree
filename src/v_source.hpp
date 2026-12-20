#pragma once
#include "model.hpp"
#include <string_view>

namespace ct {
// .v also denotes Verilog. Only opt-in inference can override that route.
// Require a standalone V module header followed by a V declaration. Ports,
// parameters, semicolons and compiler directives keep the hardware reader.
inline bool v_source(const File& file) {
    if (!file.path.ends_with(".v")) return false;
    std::string_view text=file.text;
    bool header=false;
    while (!text.empty()) {
        auto first=text.find_first_not_of(" \t\r\n");
        if (first==text.npos) break;
        text.remove_prefix(first);
        if (text.starts_with("/*")) {
            auto stop=text.find("*/",2);
            if (stop==text.npos) break;
            text.remove_prefix(stop+2);
            continue;
        }
        auto end=text.find_first_of("\r\n");
        auto line=text.substr(0,end);
        text.remove_prefix(line.size());
        line=line.substr(0,line.find("//"));
        if (line.empty()) continue;
        if (header) {
            if (line.starts_with("pub ")) line.remove_prefix(4);
            return line.starts_with("fn ") || line.starts_with("import ") ||
                   line.starts_with("struct ") || line.starts_with("enum ");
        }
        if (!line.starts_with("module ")) return false;
        line.remove_prefix(7);
        auto start=line.find_first_not_of(" \t");
        if (start==line.npos) return false;
        auto name=line.substr(start,line.find_last_not_of(" \t")-start+1);
        if (name.find_first_not_of("_0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ")!=name.npos)
            return false;
        header=true;
    }
    return false;
}
}
