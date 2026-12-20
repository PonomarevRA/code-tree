#pragma once
#include <cstddef>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace ct::queries {
// Host byte range [start,end) includes the prefix and quotes. Each output
// byte maps to its source offset. A final entry marks the closing delimiter.
struct Literal {
    size_t start,end;
    // End of the last non-comment token, even across multiline trivia.
    size_t previous=0;
    std::string value;
    std::vector<size_t> offsets;
    // Only JS/TS slash literals set regex and carry their own suffix flags.
    bool regex=false;
    std::string flags;
};

// Both literal syntax and RegExp constructors accept a limited set of flags.
bool javascript_flags(std::string_view suffix);

// The callback borrows a reused buffer for one static string at a time.
void literals(std::string_view text,std::string_view provider,
              const std::function<void(const Literal&)>& emit);
}
