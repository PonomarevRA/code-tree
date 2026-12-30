#pragma once
#include "context.hpp"
#include "wire.hpp"

namespace ct {
// Limit evidence providers to headers recognized by the native resolver.
inline bool header_path(std::string_view path) {
    return path.ends_with(".h") || path.ends_with(".hpp") || path.ends_with(".hh") || path.ends_with(".hxx");
}

// Derived evidence only. Bare flags are useful to defined(NAME), but do
// not justify guesses about a value, target architecture or compiler.
struct HeaderFlags {
    std::string guard;
    std::vector<std::string> names;
    // A name seen only in a conditional or valued definition is not proof
    // of presence or absence in the including translation unit.
    std::set<std::string,std::less<>> opaque;
    bool incomplete=false;
};
using HeaderImports=std::map<std::string,HeaderFlags,std::less<>>;
struct HeaderEvidence {
    HeaderFlags flags;
    std::vector<Include> quoted;
    std::vector<std::string> required;
    const HeaderImports* imports=nullptr;
    bool header=false,overflow=false;
};

// Encode a non-edge module record. Older readers ignore unfamiliar kinds.
inline void header_record(Writer& out,std::string_view kind,std::string_view name,Id line=0,Id column=0) {
    out.text(kind);
    out.text(name);
    out.number(line);
    out.number(column);
}

std::vector<Include> preprocess_headers(File&,const std::vector<std::string>&,std::vector<Alias>&,
                                        std::vector<MacroSignature>*,HeaderEvidence&);
Facts semantic_headers(File&,const Project&,const std::vector<std::string>&,Syntax*,uint64_t,uint32_t,
                       bool,const HeaderImports*);

// A cached graph cannot recreate a source whose preprocessing inputs changed.
struct ReplayRequired : std::invalid_argument {
    ReplayRequired():std::invalid_argument("CT_REPLAY_REQUIRED: resend dependent sources or rebuild from stream") {}
};
}
