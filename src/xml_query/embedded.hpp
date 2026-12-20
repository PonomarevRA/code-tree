#pragma once
#include "facts.hpp"

namespace ct::documents {
// Parse one decoded UTF-8 literal in an isolated scope. Node zero anchors
// the expression. All coordinates are relative to its unquoted text (UTF-16,
// one-based), and all endpoints in hardware index the returned node vector.
// Invalid or over-budget input returns only errors=1.
Facts embedded_xml(const File& expression,bool xquery);
}
