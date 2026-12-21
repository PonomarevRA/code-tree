#pragma once
#include "model.hpp"
namespace ct {
// Both kinds of evidence are anchored to the original physical source tokens.
struct Include { std::string path; Id line,column; bool system; };
enum class MacroForm : uint8_t { unknown, opaque, identity };
struct Alias { Id line,column; std::string name; MacroForm macro=MacroForm::unknown; };
// Keep signature evidence only, without retaining replacement lists.
struct MacroSignature { std::string name; MacroForm form; };
std::vector<Include> preprocess(File& file,const std::vector<std::string>& defines,std::vector<Alias>& aliases,
                                std::vector<MacroSignature>* signatures=nullptr);
}
