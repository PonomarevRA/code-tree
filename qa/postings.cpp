// Independent format checks for prefix boundaries and reserved posting rows.
#include "resolution/postings.hpp"
#include <numeric>

namespace {
using namespace ct;
using namespace ct::storage::postings;

// Keep assertions active with release optimization and NDEBUG.
void require(bool condition) {
    if (!condition) throw std::runtime_error("posting page regression");
}

// Stream an ordered run, delete one file, then compare iteration and all
// single-key searches with a logical reference independent of the offsets.
void check(size_t count,size_t files,bool dual) {
    Encoder writer(count,files,dual);
    std::vector<Posting> rows;
    for (size_t i=0;i<count;++i) {
        Id key=Id(i*uint64_t(unknown)/(count-1));
        Id file=Id(i%files);
        writer.append({key,file});
        rows.emplace_back(key,file);
    }
    auto encoded=writer.finish();
    Directory view(encoded,files,dual);
    view.validate();
    require(view.gaps.empty()==(!dual || count<8192));
    std::vector<Id> remap(files);
    std::iota(remap.begin(),remap.end(),0);
    remap[1]=unknown;
    size_t n=0;
    view.visit(remap,[&](Posting row) {
        while (n<rows.size() && rows[n].second==1) ++n;
        require(n<rows.size() && rows[n++]==row);
    });
    size_t kept=0;
    for (const auto& [key,file]:rows) {
        std::set<Id> result;
        view.lookup(key,files,result);
        require(result.size()==1 && *result.begin()==file);
        kept+=file!=1;
    }
    require(view.survivors(remap,files-1)==kept);
    require(view.survivors(remap,files)==count);
}

// Inserting a row into page zero fills its reserve. The second page starts
// at the same physical address, and reserved zeroes cannot resolve as keys.
std::string sample(size_t first) {
    Encoder writer(first+8200,257,true);
    for (size_t i=0;i<first;++i) writer.append({Id(i+1),1});
    for (Id i=0;i<8200;++i) writer.append({0xff000000u+i,256});
    return writer.finish();
}

void stability() {
    auto a=sample(31),b=sample(32),c=sample(33);
    Directory first(a,257,true),full(b,257,true),grown(c,257,true);
    first.validate();
    full.validate();
    grown.validate();
    require(first.offset(1)==full.offset(1) && grown.offset(1)==full.offset(1)+32);
    require(first.records.substr(first.offset(1)*first.stride)==full.records.substr(full.offset(1)*full.stride));
    std::set<Id> result;
    first.lookup(0,257,result);
    first.lookup(0x12000000,257,result);
    require(result.empty());
    // Overwrite the reserve byte in the first nonempty page.
    a.at(first.gaps.data()-a.data())=char(32);
    try {
        Directory(a,257,true).validate();
    } catch (const std::runtime_error&) {
        return;
    }
    throw std::runtime_error("bad posting reserve accepted");
}
}

int main() {
    for (auto count:{1028u,1029u,8191u,8192u,8193u,262144u,262145u}) {
        check(count,256,false);
        check(count,257,true);
    }
    check(8201,65537,true);
    stability();
}
