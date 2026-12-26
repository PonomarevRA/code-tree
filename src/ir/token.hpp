#pragma once
#include "documents.hpp"

namespace ct::ir {
using namespace documents;
// Token text borrows the current file. Only paired openers carry a closing index.
struct Token { View text; Id end=missing; };
}
