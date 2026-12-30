// Compare sparse USE2 edits to rebuilding a sorted directory from scratch.
#include "resolution/posting_ranges.hpp"
#include <set>

namespace {
using namespace ct;
using namespace ct::storage::postings;
using Rows=std::vector<Posting>;

// Keep failures visible in release builds.
void require(bool ok) {
    if (!ok) throw std::runtime_error("posting range regression");
}

// A set owns the oracle's logical rows, independent of the patch algorithm.
std::string encode(const std::set<Posting>& rows,size_t files) {
    Encoder writer(rows.size(),files,true);
    for (auto row:rows) writer.append(row);
    return writer.finish();
}

// Check every byte including the high-prefix directory and unused slots.
// A layout transition explicitly requests the remapping encoder instead.
void compare(std::set<Posting> rows,size_t files,Rows old,Rows fresh,bool compatible=true) {
    auto bytes=encode(rows,files);
    Directory prior(bytes,files,true);
    prior.validate();
    for (auto row:old) rows.erase(row);
    rows.insert(fresh.begin(),fresh.end());
    canonicalize(old);
    canonicalize(fresh);
    auto result=patch(prior,files,old,fresh);
    require(result.has_value()==compatible);
    if (!compatible) return;
    Directory(*result,files,true).validate();
    require(*result==encode(rows,files));
}

// Force a page to grow and another to shrink, including the empty prefixes
// between them. Real all-zero keys must not collide with the page reserve.
void pages_and_gaps(size_t files,size_t count) {
    std::set<Posting> rows;
    Id last=Id(files-1);
    for (Id n=0;n<count;++n) rows.emplace(0x80000000u+n,1);
    for (Id n=0;n<32;++n) rows.emplace(n,0);
    for (Id n=0;n<33;++n) rows.emplace(0xffffffffu-n,last);
    Rows old{{0xffffffffu,last},{0,0},{0,0}};
    Rows fresh{{0,0},{32,0},{0,0},{0x70000000u,last}};
    compare(rows,files,old,fresh);
    compare(rows,files,old,old);
    compare(rows,files,{{0,0},{1,0},{2,0}},{{0,0}});
}

// A key shared by many files requires a pair search, including the first
// and last file in the directory and several changes to the same prefix.
void shared_keys() {
    std::set<Posting> rows;
    for (Id n=0;n<65537;++n) if (n!=4096) rows.emplace(777,n);
    compare(rows,65537,{{777,65536},{777,0},{777,4095}},
            {{777,4096},{777,4096},{778,0},{1025,65536}});
}

// Test both sides of each prefix or paging layout change.
void boundaries(Id count) {
    std::set<Posting> rows;
    for (Id n=0;n<count;++n) rows.emplace(n,0);
    compare(rows,5,{{0,0}},{{1,2}});
    compare(rows,5,{},{{count,3}},false);
    rows.emplace(count,3);
    compare(rows,5,{{count,3}}, {},false);
    compare(rows,5,{{0,0}},{{1,2}});
}
}

int main() {
    compare({},1,{},{{0,0}});
    compare({{0,0}},1,{{0,0}},{});
    for (auto count:{1028u,8191u,262144u}) boundaries(count);
    for (auto files:{256u,257u,65537u,16777217u}) pages_and_gaps(files,8192);
    pages_and_gaps(65537,262145);
    shared_keys();
}
