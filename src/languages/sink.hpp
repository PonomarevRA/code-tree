#pragma once
#include "languages/registry.hpp"
#include "stream.hpp"
#include "symbols.hpp"

namespace ct::languages {
// One monotonic cursor per event stream avoids building a per-line index.
// Graph columns count UTF-16 units in decoded UTF-8. Some inputs keep CR.
class Cursor {
    size_t byte=0;
    symbols::Pos point{1,1};
public:
    symbols::Pos at(Text text,size_t offset) {
        if (offset<byte || offset>=text.size() || (static_cast<unsigned char>(text[offset])&192)==128)
            throw symbols::Invalid{};
        while (byte<offset) {
            unsigned char c=text[byte++];
            if (c=='\n' || (c=='\r' && (byte==text.size() || text[byte]!='\n'))) {
                ++point.line;
                point.column=1;
            } else if ((c&192)!=128) point.column+=1+(c>=240);
        }
        return point;
    }
};

// Never unwind through foreign callbacks. Once a sink operation has failed,
// even a plugin that ignores its status cannot publish a partial graph.
class CheckedSink {
protected:
    bool failed=false;
    template<class Action> int32_t accept(Action action) noexcept {
        if (failed) return CT_INVALID;
        try { action(); return CT_OK; }
        catch (...) { failed=true; return CT_INVALID; }
    }

    // Control bytes are reserved for internal resolution keys.
    static Text label(ct_view input) {
        if (!input.data || !input.size || input.size>1024) throw symbols::Invalid{};
        Text value(input.data,input.size);
        for (unsigned char c:value) if (c<32 || c==127) throw symbols::Invalid{};
        check_utf8(value);
        return value;
    }

    static ct_view view(const std::string& value) { return {value.data(),value.size()}; }
};
}
