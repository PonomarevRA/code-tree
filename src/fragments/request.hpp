#pragma once
#include "detect.hpp"
#include "snapshot.hpp"
#include <stdexcept>

namespace ct::fragments {
// Accept only complete UTF-8 inputs at the public boundary. Truncating a
// fragment or its call site can change the inferred language.
inline Detection recognize(Text fragment,Text context) {
    if (fragment.size()>16384 || context.size()>256)
        throw std::invalid_argument("fragment or context exceeds byte limit");
    if (fragment.find('\0')!=Text::npos || context.find('\0')!=Text::npos)
        throw std::invalid_argument("unexpected NUL");
    check_utf8(fragment);
    check_utf8(context);
    return detect(fragment,context);
}
}
