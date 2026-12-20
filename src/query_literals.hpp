#pragma once
#include "facts.hpp"

namespace ct::queries {
// Append file-local evidence. Stored ordinals of ordinary declarations do
// not change, and embedded names do not participate in host name lookup.
void append(const File& file,std::string_view language,Facts& facts);
}
