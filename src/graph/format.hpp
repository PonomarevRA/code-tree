#pragma once
#include "../snapshot.hpp"

namespace ct::graph_format {
// The low byte is the wire revision. The upper bits select exactly one
// layout. An optional sparse edge directory follows the string pool.
constexpr Id magic=0x31475443; // CTG1 family
constexpr Id revision=7;
constexpr Id compact=revision;
constexpr Id padded=revision | 0x100;
constexpr Id segmented=revision | 0x200;
constexpr Id redirected=0x400;
constexpr Id inserted=segmented | 0x800;
constexpr size_t alignment=1024;

// Strip only the known extension. Unknown flags must still fail validation.
constexpr Id layout(Id value) { return value==inserted?segmented:value & ~redirected; }

// Reject unknown revisions and flag combinations before decoding any sections.
constexpr bool valid_version(Id value) {
    return value==compact || layout(value)==padded || layout(value)==segmented;
}

// Both large dense indexes and segmented indexes reserve padding for patches.
constexpr bool uses_padding(Id value) {
    return layout(value)==padded || layout(value)==segmented;
}

// Mapped snapshots and archive metadata queries share the same opening checks.
inline void validate(const Header& header) {
    if (header.magic!=magic) throw std::runtime_error("bad snapshot header");
    if (!valid_version(header.version))
        throw std::runtime_error("unsupported graph version, rebuild the snapshot");
    if (header.edges>header.sites || header.nodes==unknown || header.sites==unknown ||
        header.metadata>=header.bytes)
        throw std::runtime_error("bad snapshot header");
}
}
