#pragma once
#include "../documents.hpp"

namespace ct::ir {
// Explicit suffixes keep arbitrary logs and assembly on their original route.
inline std::string listing_provider(std::string_view path) {
    if (path.ends_with(".mlir")) return "native-mlir";
    if (path.ends_with(".dasm") || path.ends_with(".jit") || path.ends_with(".jitasm") ||
        path.ends_with(".jitdisasm") || path.ends_with(".jit.asm") || path.ends_with(".jit.txt"))
        return "native-jit";
    return {};
}

void jit(const File& file,symbols::Output& out);
void mlir(const File& file,symbols::Output& out);

// Never expose a partial set of declarations after a malformed region.
inline Facts scan_listing(const File& file,const std::string& provider) {
    try {
        symbols::Output out(file,provider);
        if (provider=="native-jit") jit(file,out);
        else mlir(file,out);
        return out.finish();
    } catch (const symbols::Invalid&) {
        Facts facts;
        facts.errors=1;
        return facts;
    }
}
}
