#pragma once
#include <filesystem>
#include <memory>

namespace ct::local {
struct Inventory;

// Notifications are hints. The session still checks its inventory before
// publishing, including after coalesced events, queue overflow or timeout.
enum class Wake { cancelled, notification, timer };

class Watch {
    struct Native;
    std::unique_ptr<Native> native;
public:
    Watch(const std::filesystem::path& root,const Inventory& base,bool pollOnly);
    ~Watch();
    const char* backend() const;
    // Return on stdin input/EOF without consuming a command.
    Wake wait();
};
}
