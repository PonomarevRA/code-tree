#pragma once
#include "snapshot.hpp"

namespace ct::solc {
// Read a standard JSON pair, or a build-info envelope when output is empty.
// Publish only after validating all source mappings and compiler diagnostics.
std::string import_ast(const fs::path& input,const fs::path& output,const fs::path& destination);
}
