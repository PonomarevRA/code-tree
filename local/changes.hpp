#pragma once
#include "stream.hpp"
#include <map>
#include <set>
#include <sys/stat.h>

namespace ct::local {
// Compare identity as well as time and length. Editors often replace a
// complete file atomically and sometimes restore its modification time.
struct Stamp {
    dev_t device;
    ino_t inode;
    off_t size;
    time_t modified,changed;
    long mtimeNs,ctimeNs;
    bool operator==(const Stamp&) const=default;
};

struct Inventory {
    std::map<std::string,Stamp> directories,files,probes;
    std::set<std::string> indexed;
};

bool pending(const fs::path& root,const Inventory& base);

class Changes {
    const fs::path& root;
    const Inventory& base;
    bool infer;
    const Languages* languages;
    std::vector<std::string> removed,put;
    size_t drop=0,read=0;

    void discover();
    bool check();
    void plan(bool full);
public:
    Inventory current;
    bool walked=false;
    size_t reads=0,bytes=0;
    Changes(const fs::path& dir,const Inventory& previous,bool unknown,bool full,const Languages* registry=nullptr);
    bool empty() const { return removed.empty() && put.empty(); }
    bool next(Change& item);
};
}
