#pragma once
#include "../snapshot.hpp"

namespace ct::graph_format {
// The low byte is the wire revision. The upper bits select exactly one
// layout. All layouts use compressed numeric directories and string pages.
constexpr Id magic=0x31475443; // CTG1 family
constexpr Id revision=7;
constexpr Id compact=revision;
constexpr Id padded=revision | 0x100;
constexpr Id segmented=revision | 0x200;
constexpr size_t alignment=1024;

// Reject unknown revisions and flag combinations before decoding any sections.
constexpr bool valid_version(Id value) {
    return value==compact || value==padded || value==segmented;
}

// Both large dense indexes and segmented indexes reserve padding for patches.
constexpr bool uses_padding(Id value) {
    return value==padded || value==segmented;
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
