#pragma once
#include <cstddef>
#include <string_view>
#include <vector>

namespace ct::fragments {
// Parsers borrow names from the decoded input or constant strings.
// Commit only complete fragments, so a late syntax error leaves no facts.
struct Writer {
    struct Item {
        std::string_view kind,name;
        size_t offset;
    };
    std::vector<Item> items;
    bool valid=true;
    void invalid() { valid=false; }
    void add(std::string_view kind,std::string_view name,size_t byte_offset) {
        if (items.size()>=256 || name.size()>128 || name.empty()) invalid();
        if (valid) items.push_back({kind,name,byte_offset});
    }
};

void parse_data(std::string_view language,std::string_view text,Writer& out);
void parse_web_script(std::string_view language,std::string_view text,Writer& out);
}
