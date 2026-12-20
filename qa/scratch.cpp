#include "storage/scratch.hpp"

namespace {
void require(bool ok) {
    if (!ok) throw std::runtime_error("scratch check failed");
}

// Exercise both page cuts and a spill in the middle of a record.
void check(size_t budget,const std::string& data) {
    ct::storage::Scratch scratch("facts",budget);
    scratch.write({});
    scratch.replay([](auto) { require(false); });
    size_t used=0;
    for (size_t n:{1,65534,2,65537,21}) {
        scratch.write(std::string_view(data).substr(used,n));
        used+=n;
        require(scratch.size()==used);
        require(scratch.spilled()==used-std::min(budget,used));
        // Read backwards, then append another record after a partial read.
        for (size_t start:{used,used-1,used/2,size_t(0)}) {
            std::string row="prefix";
            scratch.append(start,used-start,row);
            require(row=="prefix"+data.substr(start,used-start));
        }
        std::string first;
        scratch.append(0,1,first);
        require(first==data.substr(0,1));
    }
    require(used==data.size());
    for (int i=0;i<2;++i) {
        std::string copy;
        scratch.replay([&](auto part) { copy.append(part); });
        require(copy==data);
    }
    for (size_t start:{used-1,used,used+1,SIZE_MAX}) {
        std::string out;
        bool rejected=false;
        try { scratch.append(start,2,out); }
        catch (const std::runtime_error&) { rejected=true; }
        require(rejected && out.empty());
    }
}
}

int main() {
    std::string data;
    for (size_t i=0;i<131095;++i) data.push_back(char(i%251));
    for (size_t limit:{0,1,65535,65536,65539,131072,131095,131096}) check(limit,data);
}
