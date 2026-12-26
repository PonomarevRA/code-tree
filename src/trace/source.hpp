#pragma once
#include "../trace.hpp"
#include "facts.hpp"

namespace ct::trace {
// Immutable source generation. Cached facts are reused across queries.
// A method is addressed by its declaration position, never by a bare name.
class Source {
    struct Impl;
    std::unique_ptr<Impl> impl;
public:
    Source(const fs::path& snapshot,Loader read);
    ~Source();
    const Snapshot& graph() const;
    // Returns a pinned source-free analysis. Never match a stale file.
    std::shared_ptr<const FileFacts> load(Text path);
    // Distinct root paths in first-use order. Only parsing may run in parallel.
    std::vector<std::shared_ptr<const FileFacts>> load_roots(const std::vector<Text>& paths);
    size_t parsed() const;
};
}
