// Public C++ archive contract tests. Invoked by storage_next.py in a fresh directory.
#include "archive_stats.hpp"
#include "archive/io.hpp"
#include <iostream>
#include <random>

namespace {
using namespace ct;
constexpr Text sidecar="docs.ndjson";

void require(bool ok,const char* what) {
    if (!ok) throw std::runtime_error(what);
}

template<class F> void reject(F operation) {
    try { operation(); }
    catch (const std::exception&) { return; }
    throw std::runtime_error("invalid archive operation succeeded");
}

// Read raw and compressed ranges, including zero bytes at EOF, across
// boundaries and on several threads sharing one very small cache.
void check_ranges(const fs::path& source,const std::string& reference) {
    ArchiveView view(source,16384);
    require(view.cache().resident==0 && view.cache().misses==0,"eager payload decoding");
    char byte;
    view.read(sidecar,0,&byte,1);
    require(byte==reference[0],"first byte");
    view.read(sidecar,1,&byte,1);
    require(view.cache().hits==1 && view.cache().misses==1,"missing page hit");
    view.read(sidecar,reference.size(),nullptr,0);
    reject([&]{ view.read(sidecar,reference.size(),&byte,1); });
    reject([&]{ view.read(sidecar,UINT64_MAX,&byte,1); });
    reject([&]{ view.read(sidecar,1,&byte,SIZE_MAX); });
    reject([&]{ view.read(sidecar,1,nullptr,1); });
    reject([&]{ view.size("../graph.ctg"); });

    auto compare=[&reference,view](int seed) {
        std::mt19937 random(seed);
        for (unsigned i=0;i<128;++i) {
            size_t offset=random()%reference.size();
            size_t count=std::min<size_t>(random()%20000,reference.size()-offset);
            std::string bytes(count,'\0');
            view.read(sidecar,offset,bytes.data(),count);
            require(Text(reference).substr(offset,count)==bytes,"wrong range");
            require(view.cache().resident<=view.cache().limit,"cache overflow");
        }
    };
    auto worker=std::async(std::launch::async,compare,71);
    compare(97);
    worker.get();
    require(view.cache().evictions>0,"no eviction");
    ArchiveView disabled(source,0);
    require(disabled.materialize(sidecar)==reference,"uncached mismatch");
    require(!disabled.cache().resident && !disabled.cache().hits,"disabled cache populated");
}

// Preserve all artifacts except the explicit replacement. Reverse their
// order to check that callback enumeration never affects the wire format.
std::vector<ArchiveSource> sources(const ArchiveView& view,Text replacement) {
    std::vector<ArchiveSource> result;
    for (auto name:view.names()) {
        auto read=[view,name,replacement](uint64_t offset,char* dst,size_t count) {
            if (name==sidecar) std::memcpy(dst,replacement.data()+offset,count);
            else view.read(name,offset,dst,count);
        };
        auto size=name==sidecar?replacement.size():view.size(name);
        result.push_back({name,size,std::move(read)});
    }
    std::reverse(result.begin(),result.end());
    return result;
}

// The writer rejects a foreign graph family or revision at the first frame.
// Selective reads still have to validate metadata and section directories.
void check_bad_metadata(const fs::path& source) {
    ArchiveView view(source);
    auto graph=view.materialize("graph.ctg");
    require(archive_metadata(view)==Snapshot(source.parent_path()/"base").metadata(),"stats mismatch");
    for (size_t offset:{0u,4u,8u,28u,36u}) {
        graph[offset]^=64;
        auto target=source.parent_path()/("bad"+std::to_string(offset)+".cta");
        ArchiveSource artifact{"graph.ctg",graph.size(),[&](uint64_t pos,char* dst,size_t n){
            std::memcpy(dst,graph.data()+pos,n);
        }};
        if (offset<8) {
            reject([&]{ archive_write(target,{&artifact,1},0); });
            require(!fs::exists(target),"foreign graph published");
            reject([&]{ archive_write(source,{&artifact,1},view.stats().generation); });
            require(archive_verify(source).generation==view.stats().generation,"foreign graph appended");
        } else {
            archive_write(target,{&artifact,1},0);
            archive_verify(target);
            reject([&]{ (void)archive_metadata(ArchiveView(target)); });
        }
        graph[offset]^=64;
    }
}

// Keep all unchanged artifacts pinned. The sparse writer must span page
// boundaries, merge edits within one page and reject a different inode.
void check_sparse(const fs::path& source,const std::string& reference) {
    auto path=source.parent_path()/"sparse.cta";
    fs::copy_file(source,path);
    ArchiveView base(path,4096);
    auto expected=reference;
    const ArchivePatch edits[]={{sidecar,reference.size()-1,"!"},{sidecar,4094,"abcd"},
                                {sidecar,31,"x"},{sidecar,32,"yz"}};
    for (const auto& edit:edits) expected.replace(edit.offset,edit.bytes.size(),edit.bytes);
    reject([&]{ archive_patch(source,base,edits); });
    const ArchivePatch overlap[]={{sidecar,32,"bc"},{sidecar,31,"ab"}};
    reject([&]{ archive_patch(path,base,overlap); });
    const ArchivePatch bad[]={{sidecar,UINT64_MAX,"x"},{sidecar,reference.size(),"x"},
                              {sidecar,0,""},{"wrong",0,"bad"},{"graph.ctg",0,"X"}};
    for (auto& edit:bad) reject([&]{ archive_patch(path,base,{&edit,1}); });
    require(archive_verify(path).generation==1,"rejected patches advanced the root");
    auto result=archive_patch(path,base,edits);
    require(result.generation==2 && result.forwarded && result.written<reference.size(),"no sparse writes");
    ArchiveView latest(path,0);
    require(latest.materialize(sidecar)==expected,"sparse bytes differ");
    require(base.materialize(sidecar)==reference,"old view modified by patch");
    for (auto name:base.names())
        if (name!=sidecar) require(latest.materialize(name)==base.materialize(name),"side effect");
    reject([&]{ archive_patch(path,base,edits); });
    auto noop=archive_patch(path,latest,edits);
    require(noop.generation==2 && !noop.written && noop.forwarded==noop.chunks,"no-op rewrote frames");
    auto work=archive_vacuum_async(path,VacuumMode::automatic,2);
    auto vacuum=work.get();
    require(vacuum.generation==archive_verify(path).generation,"unexpected async generation");
    reject([&]{ archive_vacuum_async(path,VacuumMode::manual,UINT64_MAX); });
}

// Readers older than both roots must still see their original data. A
// writer opened before the replacement cannot publish on the retired inode.
void check_vacuum(const fs::path& source,const std::string& reference) {
    auto path=source.parent_path()/"vacuum.cta";
    fs::copy_file(source,path);
    ArchiveView first(path,0);
    archive::Handle queued(path,O_RDWR);
    queued.lock(LOCK_EX|LOCK_NB);
    queued.lock(LOCK_UN);
    auto replacement=reference;
    for (unsigned generation=1;generation<=3;++generation) {
        replacement[4096*generation]^=1;
        auto inputs=sources(first,replacement);
        auto committed=archive_write(path,inputs,generation);
        require(committed.generation==generation+1,"append before vacuum");
    }
    ArchiveView fourth(path,0);
    reject([&]{ archive_vacuum(path,VacuumMode::manual,3); });
    auto race=[&] {
        try { return archive_vacuum(path,VacuumMode::manual,4).compacted; }
        catch (const std::runtime_error&) { return false; }
    };
    auto task=std::async(std::launch::async,race);
    auto won=race();
    require(won!=task.get(),"two publications or no vacuum");
    require(archive_space(path).generation==5,"generation reset");
    require(first.materialize(sidecar)==reference,"old mapping retired");
    require(fourth.materialize(sidecar)==replacement,"base mapping changed");
    require(ArchiveView(path).materialize(sidecar)==replacement,"vacuum lost data");
    queued.lock(LOCK_EX|LOCK_NB);
    reject([&]{ queued.require_path(path); });
    queued.lock(LOCK_UN);
    auto inputs=sources(first,reference);
    reject([&]{ archive_write(path,inputs,4); });
    require(archive_write(path,inputs,5).generation==6,"post-vacuum update failed");
    require(fourth.materialize(sidecar)==replacement,"append damaged retired mapping");
}

// The future must retain generation 1 while a concurrent writer commits
// generation 2. Reusing the same generation a second time must fail.
void check_publication(const fs::path& source,const std::string& reference) {
    ArchiveView view(source);
    auto target=source.parent_path()/"async.cta";
    auto task=archive_compact_async(source,target);
    auto updated=reference;
    updated[15991]^=1;
    auto files=sources(view,updated);
    auto next=archive_write(source,files,view.stats().generation);
    require(next.generation==2 && next.reused && next.written<updated.size(),"delta write");
    require(view.materialize(sidecar)==reference,"pinned view changed");
    require(ArchiveView(source).materialize(sidecar)==updated,"delta missing");
    require(task.get().generation==1 && ArchiveView(target).materialize(sidecar)==reference,
            "background compaction generation mismatch");
    reject([&]{ (void)archive_compact_async(source,target).get(); });
    reject([&]{ archive_write(source,files,1); });
    reject([&]{ archive_write(source,files,0); });
    require(!archive_write(source,files,2).written,"no-op appended data");

    files.push_back(files.front());
    reject([&]{ archive_write(source,files,2); });
    files.back().name="unexpected.bin";
    reject([&]{ archive_write(source,files,2); });
    files.pop_back();
    // A producer failure after the first full window leaves no visible root.
    for (auto& f:files) if (f.name==sidecar) {
        f.size=400000;
        f.read=[](uint64_t pos,char* dst,size_t n) {
            if (pos) throw std::runtime_error("simulated producer failure");
            std::memset(dst,42,n);
        };
    }
    reject([&]{ archive_write(source,files,2); });
    require(archive_verify(source).generation==2,"failed producer published a root");
    require(ArchiveView(source).materialize(sidecar)==updated,"older revision damaged");
    auto fresh=source.parent_path()/"failed.cta";
    reject([&]{ archive_write(fresh,files,0); });
    require(!fs::exists(fresh),"failed producer published an archive");
}
}

int main(int argc,char** argv) {
    try {
        if (argc!=3) return 2;
        ct::Mapping expected(argv[2]);
        std::string bytes(expected.view());
        check_ranges(argv[1],bytes);
        check_bad_metadata(argv[1]);
        check_sparse(argv[1],bytes);
        check_vacuum(argv[1],bytes);
        check_publication(argv[1],bytes);
    } catch (const std::exception& error) {
        std::cerr<<error.what()<<'\n';
        return 1;
    }
}
