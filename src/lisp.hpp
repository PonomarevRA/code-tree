#pragma once
#include "facts.hpp"
#include "profile_data.hpp"

namespace ct::lisp {
std::string provider(std::string_view path);
bool candidate(std::string_view text);
Facts scan(const File& file,std::string language);
profile::Evidence observations(const File& file);
}
