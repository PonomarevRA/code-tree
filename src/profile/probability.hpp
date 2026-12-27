#pragma once
#include <cmath>
#include <string_view>
#if defined(__APPLE__)
#include <locale.h>
#include <string>
#include <xlocale.h>
#else
#include <charconv>
#endif

namespace ct::profile {
// Parse a complete decimal probability without changing the caller's numeric locale.
inline bool probability(std::string_view token, double& value) {
#if defined(__APPLE__)
    // Xcode 16.4 has integer from_chars only. strtod_l also accepts whitespace,
    // leading '+' and hex floats, which are invalid in the CLI and CTCAL formats.
    if (token.empty() || token.find_first_not_of("0123456789.eE+-") != token.npos ||
        token.front()=='+') return false;
    struct NumericLocale {
        locale_t handle=newlocale(LC_NUMERIC_MASK,"C",nullptr);
        ~NumericLocale() { if (handle) freelocale(handle); }
    };
    static const NumericLocale classic;
    if (!classic.handle) return false;
    // Calibration rows are slices of a mapping, not null-terminated strings.
    std::string text(token);
    char* end=nullptr;
    value=strtod_l(text.c_str(),&end,classic.handle);
    if (end!=text.c_str()+text.size()) return false;
    // Keep subnormals but reject nonzero significands that rounded to zero.
    if (value==0 && token.substr(0,token.find_first_of("eE")).find_first_of("123456789")!=token.npos)
        return false;
#else
    if (token.empty()) return false;
    const char* end=token.data()+token.size();
    auto result=std::from_chars(token.data(),end,value);
    if (result.ec!=std::errc{} || result.ptr!=end) return false;
#endif
    return std::isfinite(value) && value>=0 && value<=1;
}
}
