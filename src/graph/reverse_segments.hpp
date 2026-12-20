#pragma once
#include "../codec.hpp"

namespace ct::reverse_segments {
// Each segment groups exactly one page of destination vertices. The fixed group size
// lets a patch find its boundaries without traversing intervening targets.
constexpr size_t targets=codec::rows;
constexpr size_t slack=8;
constexpr size_t quantum=32;

// Reserve 8..39 zero words per segment. Capacity depends only on live count,
// so cold builds and edits choose identical layouts regardless of history.
constexpr size_t capacity(size_t live) {
    return (live+slack+quantum-1)/quantum*quantum;
}

// Check dimensions from the header before following any reverse offsets.
constexpr bool valid_size(size_t nodes,size_t live,size_t slots) {
    size_t groups=(nodes+targets-1)/targets;
    return slots%quantum==0 && slots>=live+slack*groups &&
           slots<=live+(slack+quantum-1)*groups;
}

// The final page may contain fewer targets.
constexpr bool ends_after(size_t id,size_t count) {
    return (id+1)%targets==0 || id+1==count;
}
}
