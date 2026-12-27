// Exercise mmap reads, admission pressure and exact single-frame decoding.
#include "archive/format.hpp"
#include "graph/format.hpp"
#include "storage/validation.hpp"
#include <iostream>

namespace {
using namespace ct;
constexpr auto page=archive::maxChunk;

void require(bool ok,const char* what) {
    if (!ok) throw std::runtime_error(what);
}

// Unwinding before the explicit wait must still join all started lanes.
void validation_lifetime() {
    int result=0;
    try {
        storage::ValidationWorker worker;
        worker.start([&result] { result=1; });
        throw std::runtime_error("interrupted validation");
    } catch (const std::runtime_error&) {
        require(result==1,"validation outlived its inputs");
    }
    storage::ValidationWorker worker;
    worker.start([&result] { result=2; });
    worker.join();
    require(result==2,"validation result unavailable after join");
}

// Fill distinct compressible pages. A large scan must not evict or promote
// entries and must not admit even the short final page.
void scans(const fs::path& path) {
    std::string data;
    for (char value='a';value<='h';++value) data.append(page,value);
    data.append(91,'z');
    // Keep the cache fixture synthetic while supplying a valid opening header.
    Header header{graph_format::magic,graph_format::compact,0,0,0,0,1,0,0};
    std::memcpy(data.data(),&header,sizeof(header));
    ArchiveSource source{"graph.ctg",data.size(),[&](uint64_t pos,char* dst,size_t count) {
        std::memcpy(dst,data.data()+pos,count);
    }};
    archive_write(path,{&source,1},0);
    ArchiveView view(path,page);
    char hot;
    view.read(source.name,sizeof(header),&hot,1);
    require(hot=='a' && view.cache().resident>0,"missing hot page");
    auto before=view.cache();
    require(view.materialize(source.name)==data,"scan changed bytes");
    auto after=view.cache();
    require(after.hits>before.hits && after.misses>before.misses,"scan skipped cache checks");
    require(after.evictions==0 && after.resident==before.resident,"scan displaced a page");
    view.read(source.name,sizeof(header),&hot,1);
    require(view.cache().hits==after.hits+1,"hot page was lost");
    view.verify();
    require(view.cache().hits==after.hits+1 && view.cache().misses==after.misses,"verify used cache");

    // Read both partial ends and whole interior pages without admission.
    for (size_t limit:{0u,1u,4095u}) {
        ArchiveView small(path,limit);
        std::string bytes(data.size(),'!');
        small.read(source.name,1,bytes.data()+1,data.size()-2);
        require(bytes.front()=='!' && bytes.back()=='!',"read overwrote guards");
        require(Text(bytes).substr(1,bytes.size()-2)==Text(data).substr(1,data.size()-2),"wrong partial scan");
        auto stats=small.cache();
        require(!stats.resident && !stats.hits && stats.misses,"partial scan admitted pages");
    }
}

// Malformed token lengths, short frames and trailing bytes must all fail
// within the caller's stated destination, even when the decoder writes a prefix.
void malformed() {
    std::string payload(256,'r');
    std::string out(payload.size()+2,'!');
    auto dst=std::span<char>(out).subspan(1,payload.size());
    auto valid=codec::pack_record(payload);
    codec::unpack_frame(valid,dst);
    require(Text(dst.data(),dst.size())==payload,"overlapping LZ copy");
    auto reject=[&](Text block) {
        try {
            codec::unpack_frame(block,dst);
        } catch (const std::runtime_error&) {
            require(out.front()=='!' && out.back()=='!',"malformed frame overwrote guards");
            return;
        }
        throw std::runtime_error("invalid frame accepted");
    };
    reject(valid+valid);
    reject(Text(valid).substr(0,3));
    reject(Text(valid).substr(0,valid.size()-1));
    // The final match in a repeated-byte block consumes fewer than 131 bytes.
    auto bad=valid;
    bad.at(bad.size()-3)=char(255);
    reject(bad);
    bad=valid;
    bad.at(bad.size()-3)=char(128);
    reject(bad);
    bad=valid;
    bad.at(bad.size()-1)=bad.at(bad.size()-2)=0;
    reject(bad);
}
}

int main() {
    try {
        ct::archive::Stage temp(ct::fs::temp_directory_path()/"cache-pages");
        scans(temp.ready());
        malformed();
        validation_lifetime();
    } catch (const std::exception& e) {
        std::cerr<<e.what()<<'\n';
        return 1;
    }
}
