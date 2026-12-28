#pragma once
#include "snapshot.hpp"
#include <map>

namespace ct {
namespace archive { struct Handle; }
// Optional CLI inventory of decoder rejections. Never part of CTG, CTI or archive payloads.
class InputSummary {
    using Key=std::pair<uint64_t,uint64_t>;
    enum class Reason : uint8_t { binary, utf8, wide, other, count };
    std::map<Key,Reason> skipped;
    size_t accepted=0;
    uint64_t original=0;
    bool hadRecord=false;
    bool known=true;
    static Key key(Text path);
public:
    // Only track rejected paths. A successful PUT or DEL retires the saved rejection.
    void reject(Text path,Text reason);
    bool forget(Text path);
    // Count graph inputs, including files for which analysis reported errors.
    void finish(size_t indexed) { accepted=indexed; }
    std::string json() const;

    // A missing, mismatched or invalid sidecar cannot establish a zero count.
    static InputSummary load(const fs::path& snapshot,uint64_t generation=0);
    // Preserve the independent input revision across concurrent archive updates.
    std::shared_ptr<archive::Handle> reserve_update(const fs::path& snapshot) const;
    static std::shared_ptr<archive::Handle> reserve_pack(const fs::path& snapshot);
    // A graph no-op may need to publish a new inventory as its only persistent change.
    void save(const fs::path& snapshot,uint64_t generation=0,bool inventoryOnly=false) const;
};
}
