// A second writer claims the destination after encoding and before publication.
#include "archive/io.hpp"
#include <fstream>
#include <iostream>

namespace fs=std::filesystem;
using ct::archive::publish_directory;

// Distinguish a preserved directory from a different empty directory at the same path.
static ino_t identity(const fs::path& path) {
    struct stat info{};
    if (stat(path.c_str(),&info)!=0 || !S_ISDIR(info.st_mode))
        throw std::runtime_error("missing directory");
    return info.st_ino;
}

// The future is a barrier. No sleeps, retries or assumptions on scheduling.
static void collision(const fs::path& parent,bool empty) {
    auto dest=parent/(empty?"empty":"populated");
    ino_t before=0;
    try {
        publish_directory(dest,[&](const fs::path& ready) {
            fs::create_directory(ready);
            std::ofstream(ready/"graph.ctg")<<"candidate";
            before=std::async(std::launch::async,[&] {
                fs::create_directory(dest);
                if (!empty) std::ofstream(dest/"winner")<<"original";
                return identity(dest);
            }).get();
        });
        throw std::runtime_error("competing publication replaced");
    } catch (const std::system_error& e) {
        if (e.code().value()!=EEXIST && e.code().value()!=ENOTEMPTY) throw;
    }
    if (!before || identity(dest)!=before || fs::exists(dest/"graph.ctg") || fs::is_empty(dest)!=empty)
        throw std::runtime_error("competing directory lost");
    std::string content;
    if (!empty && (!(std::ifstream(dest/"winner")>>content) || content!="original"))
        throw std::runtime_error("competing content changed");
}

// Isolate all paths in a temporary sandbox and check cleanup after both outcomes.
int main() {
    ct::archive::Stage tree(fs::temp_directory_path()/"code-tree-test");
    auto root=tree.ready();
    fs::create_directory(root);
    collision(root,true);
    collision(root,false);
    publish_directory(root/"free",[](const fs::path& ready) {
        fs::create_directory(ready);
        std::ofstream(ready/"graph.ctg")<<"complete";
    });
    if (!fs::is_regular_file(root/"free"/"graph.ctg") ||
        std::distance(fs::directory_iterator(root),fs::directory_iterator{})!=3)
        throw std::runtime_error("staging cleanup or publication failed");
    std::cout<<"PASS: empty and populated competitors preserved, free destination published, staging clean\n";
}
