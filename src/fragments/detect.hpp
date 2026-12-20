#pragma once
#include <string_view>

namespace ct::fragments {
// Scores measure syntax evidence, not calibrated probabilities. All views
// in the result are static, including the reason for abstaining.
struct Detection {
    std::string_view language;
    unsigned score;
    std::string_view reason;
    // Suppress inference on known non-code arguments and regex sites
    // already handled by the host-specific pattern and flag scanner.
    bool skip_host=false;
};

// Context is the API name or source immediately preceding a literal.
Detection detect(std::string_view text,std::string_view context);
}
