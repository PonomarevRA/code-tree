#pragma once
#include "snapshot.hpp"
#include <functional>
#include <iosfwd>

namespace ct::trace {
// One session is pinned to a single generation of an incremental snapshot.
// A loader returns the raw bytes for a normalized path, or throws on failure.
using Loader=std::function<std::string(Text)>;
enum class Direction { backward,forward,both };
struct Request {
    std::vector<std::string> points;
    Direction direction=Direction::backward;
    size_t budget=10000;
};
class Session {
    struct Impl;
    std::unique_ptr<Impl> impl;
public:
    Session(const fs::path& snapshot,Loader read);
    ~Session();
    void query(const Request& request,std::ostream& out);
};
Loader directory_loader(const fs::path& root);
}
