#pragma once
#include "model.hpp"
#include <utility>
namespace ct {
// Both kinds of evidence are anchored to the original physical source tokens.
struct Include { std::string path; Id line,column; bool system; };
enum class MacroForm : uint8_t { unknown, opaque, identity };
struct Alias { Id line,column; std::string name; MacroForm macro=MacroForm::unknown; };
// Keep signature evidence only, without retaining replacement lists.
struct MacroSignature { std::string name; MacroForm form; };
std::vector<Include> preprocess(File& file,const std::vector<std::string>& defines,std::vector<Alias>& aliases,
                                std::vector<MacroSignature>* signatures=nullptr);
// Keep quoted local imports separate from the headers consumed by C/C++.
struct AppleDirectives {
    std::vector<Include> imports;
    std::vector<Alias> aliases;
    // Sorted physical line and UTF-16 column of each omitted group or uncertain identifier.
    std::vector<std::pair<Id,Id>> gaps;
};
AppleDirectives preprocess_apple(File& file,const std::vector<std::string>& defines);
}
