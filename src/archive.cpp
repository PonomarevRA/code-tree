#include "archive_view.hpp"
#include "graph/format.hpp"
#include "archive/publication.hpp"
#include "archive/history.hpp"
#include "archive_session.hpp"
#include "profile_store.hpp"
#include <memory>
#include <set>
#include <unordered_map>

namespace ct::archive {
namespace {
using Files=std::set<std::string,std::less<>>;
using Inputs=std::array<const ArchiveSource*,names.size()>;

// The manifest starts with graph.ctg. Its first chunk holds the entire
// header because every non-final chunk is at least minChunk bytes. Check
// that header in the current buffer before accepting or copying any frame.
void check_graph_header(Text first) {
    static_assert(minChunk>=sizeof(Header));
    if (first.size()<sizeof(Header)) throw std::runtime_error("short graph header");
    Header graph;
    std::memcpy(&graph,first.data(),sizeof(graph));
    graph_format::validate(graph);
}

// Canonical order makes a direct write byte-identical to directory packing.
// Reject unknown, duplicate or structurally impossible sources before I/O.
Inputs order(std::span<const ArchiveSource> files) {
    Inputs result{};
    uint64_t available=maxRefs*uint64_t(maxChunk);
    for (const auto& source:files) {
        auto it=std::find(names.begin(),names.end(),source.name);
        if (it==names.end() || result[it-names.begin()] || !source.read)
            throw std::invalid_argument("invalid archive source");
        if (source.size>available) throw std::length_error("archive source too large");
        available-=source.size;
        result[it-names.begin()]=&source;
    }
    if (!result[0] || !result[0]->size) throw std::invalid_argument("missing graph.ctg");
    return result;
}

// Never include unrelated files or paths controlled by an archive author.
Files inspect(const fs::path& folder) {
    if (!fs::is_directory(fs::symlink_status(folder)))
        throw std::runtime_error("expected a snapshot directory");
    Files found{};
    for (auto& entry:fs::directory_iterator(folder)) {
        auto name=entry.path().filename().string();
        auto it=std::find(names.begin(),names.end(),name);
        if (it==names.end() || !fs::is_regular_file(entry.symlink_status()))
            throw std::runtime_error("unexpected snapshot entry");
        found.insert(std::move(name));
    }
    if (!found.contains("graph.ctg")) throw std::runtime_error("missing graph.ctg");
    return found;
}

// Check the graph and optional profile for both directory publication paths.
// Keep the verified profile alive when the caller will copy it into an archive.
std::unique_ptr<ct::Mapping> verify_graph(const fs::path& folder,const Snapshot& graph,bool hasProfile) {
    graph.verify();
    bool expected=graph.metadata().find(R"("probabilistic":true)")!=Text::npos;
    if (expected!=hasProfile) throw std::runtime_error("archive profile mismatch");
    return hasProfile ? profile::verify(folder,graph) : nullptr;
}

// Keep the exact validated mappings alive through publication, even when a
// replacement writer waits for the archive lock and input paths are renamed.
class PackInput {
    storage::Spool pinned;
public:
    std::map<Text,Text> artifacts;

    // Pin the exact set of files declared by the index before opening a writer.
    // Standalone graphs may carry documentation without an index checksum.
    explicit PackInput(const fs::path& folder) {
        const auto present=inspect(folder);
        if (present.contains("facts.cti")) {
            Options options;
            options.previous=folder;
            storage::load_cache(options,pinned,storage::CacheUse::pack);
            artifacts["facts.cti"]=pinned.cache->view();
            if (pinned.symbols) artifacts["symbols.cts"]=pinned.symbols->encoded();
            if (pinned.bindings) artifacts["bindings.ctb"]=pinned.bindings->view();
        } else {
            if (present.contains("symbols.cts") || present.contains("bindings.ctb"))
                throw std::runtime_error("missing facts.cti for incremental index");
            pinned.graph=std::make_unique<Snapshot>(folder);
            if (present.contains("docs.ndjson"))
                pinned.docs=std::make_unique<ct::Mapping>(folder/"docs.ndjson",true);
        }
        if (pinned.docs) artifacts["docs.ndjson"]=pinned.docs->view();
        pinned.profileMap=verify_graph(folder,*pinned.graph,present.contains("profile.ctp"));
        if (pinned.profileMap) artifacts["profile.ctp"]=pinned.profileMap->view();
        artifacts["graph.ctg"]=pinned.graph->encoded();
        // Readers discover sidecars by name. Reject both undeclared files
        // and a required file that appeared after the directory scan.
        for (auto name:names) {
            if (present.contains(name)!=artifacts.contains(name))
                throw std::runtime_error(std::string("snapshot index membership mismatch: ")+name);
        }
    }
};

// Keep only references in RAM. New chunks are immediately readable through
// the same descriptor, so repeats within this revision share storage too.
class Appender {
    const Handle& file;
    Mapping committed;
    Root base;
    History history;
    size_t overlapBudget=1u<<20;
    uint64_t cursor=header;
    ArchiveStats stats;
    std::unordered_multimap<uint64_t,Chunk> index;
    Writer manifest;
    std::string scratch;
    // Destruction is in reverse order, so LOCK_EX ends before index cleanup.
    Publication publication{file};

    // The constructor verified the immutable prefix and established one
    // descriptor per physical offset. Keep the most recent decoded candidate
    // in the existing buffer. Reuse still requires an exact byte comparison.
    uint64_t decodedOffset=0;
    Text prior(const Chunk& ref) {
        if (ref.offset<base.offset && ref.size==ref.stored) return committed.data(ref);
        if (decodedOffset!=ref.offset) {
            if (ref.offset<base.offset) {
                scratch.resize(ref.size);
                codec::unpack_frame(committed.data(ref),{scratch.data(),scratch.size()});
            } else decode(file,ref,scratch);
            decodedOffset=ref.offset;
        }
        return scratch;
    }

    // A damaged historical descriptor could alias part of a live frame.
    // Bound overlap checks across all successful hints in one publication.
    bool disjoint(const Chunk& ref) {
        overlapBudget-=index.size();
        for (const auto& entry:index) {
            const auto& other=entry.second;
            if (ref.offset<other.offset+other.stored && other.offset<ref.offset+ref.stored) return false;
        }
        return true;
    }

    // Compare decompressed bytes for every candidate with a matching digest.
    Chunk store(Text data,size_t position,bool page=false) {
        auto hash=digest(data);
        auto [it,end]=index.equal_range(hash);
        for (;it!=end;++it) {
            const auto& ref=it->second;
            if (ref.size==data.size() && prior(ref)==data) {
                if (!page) ++stats.reused;
                return ref;
            }
        }
        if (index.size()<=overlapBudget) {
            auto old=history.find(committed,position,page,hash,data);
            if (old && disjoint(*old)) {
                index.emplace(hash,*old);
                if (!page) ++stats.reused;
                return *old;
            }
        }
        auto packed=codec::pack_record(data);
        Text stored=packed.size()<data.size() ? Text(packed) : data;
        Id frameCheck=stored.size()==data.size() ? 0 : Id(digest(stored));
        Chunk ref{cursor,hash,uint16_t(data.size()),uint16_t(stored.size()),frameCheck};
        file.write(cursor,stored);
        stats.written+=stored.size();
        cursor+=stored.size();
        index.emplace(hash,ref);
        return ref;
    }

    // After an insertion the rolling cut may cross an old boundary. Only
    // forward a descriptor after the two streams meet again. An old final
    // chunk may have ended at EOF rather than a real cut, so re-cut on growth.
    struct Previous {
        const Artifact* file=nullptr;
        const ArchiveDelta* delta=nullptr;
        size_t index=0;

        const Chunk* reusable(uint64_t offset,uint64_t size) {
            if (!file) return nullptr;
            while (index<file->chunks.size() && file->chunks[index].end<=offset) ++index;
            if (index==file->chunks.size()) return nullptr;
            auto& item=file->chunks[index];
            if (item.end-item.ref.size!=offset || item.end>size ||
                (item.end==file->size() && size>item.end)) return nullptr;
            return delta->unchanged(offset,item.ref.size) ? &item.ref : nullptr;
        }
    };

    // Unchanged spans can advance beyond the buffered window without a
    // source read. Carry at most one uncut suffix when refilling the buffer.
    template<class Read>
    void append(Id id,uint64_t size,Read read,Previous previous) {
        manifest.number(id);
        auto placeholder=manifest.data.size();
        manifest.number(0);
        Id count=0;
        uint64_t offset=0;
        std::array<char,8*maxChunk> buffer;
        Text pending;
        while (offset<size) {
            if (stats.chunks>=maxRefs) throw std::length_error("archive chunk limit exceeded");
            auto ref=previous.reusable(offset,size);
            size_t n;
            if (ref) {
                manifest.data.append(bytes(*ref));
                n=ref->size;
                ++stats.forwarded;
                ++stats.reused;
            } else {
                if (pending.size()<maxChunk && pending.size()<size-offset) {
                    auto left=pending.size();
                    if (left) std::memmove(buffer.data(),pending.data(),left);
                    // A single sparse edit often precedes many forwarded extents.
                    // Limit read-ahead there to one rolling-chunk window.
                    auto window=previous.file && previous.file->present ? maxChunk : buffer.size();
                    auto length=std::min<uint64_t>(size-offset,window);
                    read(offset+left,buffer.data()+left,length-left);
                    pending=Text(buffer.data(),length);
                }
                if (!id && !offset) check_graph_header(pending);
                n=cut(pending);
                auto chunk=store(pending.substr(0,n),manifest.data.size());
                manifest.data.append(bytes(chunk));
            }
            pending.remove_prefix(std::min(pending.size(),n));
            offset+=n;
            ++count;
            ++stats.chunks;
        }
        std::memcpy(manifest.data.data()+placeholder,&count,sizeof(count));
        stats.bytes+=size;
        ++stats.files;
    }

    // Validate each physical frame once. Reject aliases with inconsistent
    // lengths or checksums even when both decode as valid byte prefixes.
    // The directory reader has already checked all directory pages.
    void remember(const Chunk& ref,bool page=false) {
        auto it=index.find(ref.offset);
        if (it!=index.end()) {
            if (bytes(it->second)!=bytes(ref))
                throw std::runtime_error("conflicting archive references");
            return;
        }
        if (!page) {
            auto data=checked_chunk(committed.data(ref),ref,scratch);
            if (index.empty()) check_graph_header(data);
        }
        index.emplace(ref.offset,ref);
    }

    // Reuse existing page extents, counting only actual payload references
    // in stats.chunks and stats.reused. Small directories stay inline.
    void paginate(Root& root) {
        if (manifest.data.size()<=maxPage) return;
        Text rest=manifest.data;
        root.directoryBytes=rest.size();
        root.directoryHash=digest(rest);
        std::string pages;
        while (!rest.empty()) {
            size_t length=cut(rest,true);
            auto page=store(rest.substr(0,length),pages.size(),true);
            pages.append(bytes(page));
            rest.remove_prefix(length);
        }
        manifest.data=std::move(pages);
    }

    // A no-op leaves the archive completely untouched, including both roots.
    bool identical() const {
        if (stats.written || base.length!=manifest.data.size()) return false;
        return committed.directory(base)==manifest.data;
    }

    // Check every active frame before reserving the writer slot. Temporary
    // directory and offset-table allocations also end before the lock.
    void prepare() {
        committed.open(file,base.offset+base.length);
        std::vector<Chunk> pages;
        visit_refs(file,base,[](Id,Id){},[this](const Chunk& ref) { remember(ref); },&pages);
        for (const auto& page:pages) remember(page,true);
        // Once the input directory is released, repurpose the same nodes
        // for content lookup without making another copy of the descriptors.
        decltype(index) offsets;
        offsets.swap(index);
        index.reserve(offsets.size());
        while (!offsets.empty()) {
            auto entry=offsets.extract(offsets.begin());
            entry.key()=entry.mapped().hash;
            index.insert(std::move(entry));
        }
        cursor=base.offset+base.length;
    }

public:
    // Private staging files have no shared prefix. For existing files,
    // only the final root check, write and publication require LOCK_EX.
    Appender(const Handle& target,bool fresh,uint64_t expected,const fs::path& path={}):file(target) {
        if (fresh) {
            file.size(true);
            return;
        }
        Root previous;
        base=publication.pin(path,expected,&previous);
        history.pin(previous,base);
        prepare();
        publication.acquire(path);
    }

    // Publish only pinned bytes in canonical order. No input path is reopened
    // after waiting for the destination lock.
    ArchiveStats publish(const PackInput& files) {
        for (Id i=0;i<names.size();++i) {
            auto it=files.artifacts.find(names[i]);
            if (it==files.artifacts.end()) continue;
            Text bytes=it->second;
            append(i,bytes.size(),[bytes](uint64_t offset,char* dst,size_t n) {
                std::memcpy(dst,bytes.data()+offset,n);
            },{});
        }
        return commit();
    }

    // The producer need not materialize a directory. Each rolling window
    // may span multiple changed and reused regions of a logical artifact.
    ArchiveStats publish(const Inputs& inputs) {
        for (Id i=0;i<names.size();++i)
            if (inputs[i]) append(i,inputs[i]->size,inputs[i]->read,{});
        return commit();
    }

    // Only internal ArchiveDelta instances can attest to page equality.
    // Never accept caller hints from the public callback-based API.
    ArchiveStats publish_delta(const Inputs& inputs,const std::map<std::string,ArchiveDelta>& changes,
                               const std::array<Artifact,names.size()>& prior,
                               const Root& pinned,const struct stat& identity) {
        struct stat current{};
        if (fstat(file.fd,&current)) fail("identify archive writer");
        if (current.st_dev!=identity.st_dev || current.st_ino!=identity.st_ino || bytes(pinned)!=bytes(base))
            throw std::runtime_error("archive view no longer current");
        for (Id i=0;i<names.size();++i) {
            auto input=inputs[i];
            if (input) append(i,input->size,input->read,{&prior[i],&changes.at(input->name)});
        }
        return commit();
    }

    // Relocate live frames verbatim after integrity checks. Repeated logical
    // references to one extent keep sharing a single physical copy, even if
    // different artifacts refer to it. Only directory pages are re-encoded.
    ArchiveStats compact(const Mapping& mapping,const std::array<Artifact,names.size()>& files) {
        std::unordered_map<uint64_t,Chunk> moved;
        for (Id id=0;id<files.size();++id) {
            if (!files[id].present) continue;
            manifest.number(id);
            manifest.number(Id(files[id].chunks.size()));
            ++stats.files;
            for (auto& extent:files[id].chunks) {
                auto& ref=extent.ref;
                auto [it,fresh]=moved.try_emplace(ref.offset,ref);
                auto& relocated=it->second;
                if (fresh) {
                    auto stored=mapping.data(ref);
                    checked_chunk(stored,ref,scratch);
                    relocated.offset=cursor;
                    file.write(cursor,stored);
                    cursor+=stored.size();
                    stats.written+=stored.size();
                } else {
                    auto original=relocated;
                    original.offset=ref.offset;
                    if (bytes(original)!=bytes(ref))
                        throw std::runtime_error("conflicting archive references");
                    ++stats.reused;
                }
                manifest.data.append(bytes(relocated));
                stats.bytes+=ref.size;
                ++stats.chunks;
            }
        }
        return commit();
    }

private:
    // Publish only after every producer returned successfully. A failed
    // producer may leave a tail but never a root pointing into that tail.
    ArchiveStats commit() {
        stats.generation=base.generation;
        if (!base.directoryBytes && identical()) return stats;
        Root next;
        paginate(next);
        if (base.directoryBytes && next.directoryBytes && identical()) return stats;
        next.generation=++stats.generation;
        next.offset=cursor;
        next.length=manifest.data.size();
        next.hash=digest(manifest.data);
        next.check=checksum(next);
        file.write(cursor,manifest.data);
        if (ftruncate(file.fd,cursor+next.length)) fail("finish archive");
        file.sync();
        file.write((base.generation%2)*sizeof(Root),bytes(next));
        file.sync();
        stats.written+=next.length+sizeof(Root);
        return stats;
    }
};

// Validate while streaming to an unpublished directory.
ArchiveStats read_snapshot(const fs::path& path,const fs::path& folder) {
    Handle file(path,O_RDONLY);
    file.lock(LOCK_SH);
    auto root=current(file,file.size());
    file.lock(LOCK_UN);
    std::unique_ptr<Handle> out;
    uint64_t offset=0;
    auto start=[&](Id id) {
        if (out) out->finish();
        out=std::make_unique<Handle>(folder/names[id],O_WRONLY|O_CREAT|O_EXCL);
        offset=0;
    };
    bool first=true;
    auto consume=[&](const Chunk&,Text data) {
        if (first) check_graph_header(data);
        first=false;
        out->write(offset,data);
        offset+=data.size();
    };
    auto stats=visit(file,root,start,consume);
    if (out) out->finish();
    stats.written=stats.bytes;
    return stats;
}
}
}

namespace ct {
ArchiveStats archive_pack(const fs::path& folder,const fs::path& path,uint64_t expected) {
    if (!expected && !fs::exists(fs::symlink_status(path))) return archive_create(folder,path);
    archive::PackInput files(folder);
    archive::Handle file(path,O_RDWR);
    return archive::Appender(file,false,expected,path).publish(files);
}

ArchiveStats archive_create(const fs::path& folder,const fs::path& path) {
    archive::PackInput files(folder);
    // Keep the snapshot immutable even if the requested destination includes
    // a missing subdirectory or an alias for the source directory.
    auto relative=fs::weakly_canonical(fs::absolute(path)).lexically_relative(fs::canonical(folder));
    if (!relative.empty() && *relative.begin()!="..")
        throw std::runtime_error("archive destination inside source snapshot");
    archive::Stage stage(path);
    archive::Handle file(stage.ready(),O_RDWR|O_CREAT|O_EXCL);
    auto stats=archive::Appender(file,true,0).publish(files);
    stage.publish(path);
    return stats;
}

ArchiveStats archive_verify(const fs::path& path) {
    // A full verification needs no random-access directory or page cache.
    archive::Handle file(path,O_RDONLY);
    file.lock(LOCK_SH);
    auto root=archive::current(file,file.size());
    file.lock(LOCK_UN);
    archive::Mapping mapping;
    mapping.open(file,root.offset+root.length);
    std::string scratch;
    bool first=true;
    return archive::visit_refs(file,root,[](Id,Id){},[&](const archive::Chunk& ref) {
        auto data=archive::checked_chunk(mapping.data(ref),ref,scratch);
        if (first) archive::check_graph_header(data);
        first=false;
    });
}

ArchiveStats archive_unpack(const fs::path& path,const fs::path& folder) {
    if (fs::exists(fs::symlink_status(folder))) throw std::runtime_error("output exists");
    archive::Stage stage(folder);
    auto ready=stage.ready();
    fs::create_directory(ready);
    auto stats=archive::read_snapshot(path,ready);
    auto files=archive::inspect(ready);
    archive::verify_graph(ready,Snapshot(ready),files.contains("profile.ctp"));
    stage.publish(folder);
    return stats;
}

ArchiveView::ArchiveView(const fs::path& path,size_t cacheBytes)
    :state(std::make_shared<State>(path,cacheBytes)) {}
ArchiveStats ArchiveView::stats() const { return state->stats; }
ArchiveCacheStats ArchiveView::cache() const { return state->pages.stats(); }
bool ArchiveView::contains(Text name) const { return state->find(name)!=nullptr; }
uint64_t ArchiveView::size(Text name) const { return state->require(name).size(); }

std::vector<std::string> ArchiveView::names() const {
    std::vector<std::string> result;
    for (Id i=0;i<state->files.size();++i)
        if (state->files[i].present) result.emplace_back(archive::names[i]);
    return result;
}

// Skip all earlier chunks. Only decode those intersecting the requested range.
void ArchiveView::read(Text name,uint64_t offset,char* dst,size_t count) const {
    auto& file=state->require(name);
    if (offset>file.size() || count>file.size()-offset || (!dst && count))
        throw std::out_of_range("invalid archive range");
    const size_t request=count;
    auto current=std::upper_bound(file.chunks.begin(),file.chunks.end(),offset,
        [](uint64_t pos,const archive::Artifact::Extent& e){ return pos<e.end; });
    while (count) {
        auto& ref=current->ref;
        size_t skip=offset-(current->end-ref.size);
        size_t take=std::min(count,ref.size-skip);
        state->pages.copy(ref,state->mapping.data(ref),skip,dst,take,request);
        count-=take;
        offset+=take;
        dst+=take;
        ++current;
    }
}

// Contiguous consumers explicitly opt into copying a whole logical artifact.
std::string ArchiveView::materialize(Text name) const {
    auto length=size(name);
    if (length>SIZE_MAX) throw std::length_error("archive artifact too large");
    std::string result(size_t(length),'\0');
    read(name,0,result.data(),result.size());
    return result;
}

void ArchiveView::verify() const {
    // Recheck even hot pages directly from the pinned mapping.
    std::array<char,archive::maxChunk> scratch;
    bool first=true;
    for (auto& file:state->files) {
        for (auto& extent:file.chunks) {
            auto& ref=extent.ref;
            auto stored=state->mapping.data(ref);
            if (ref.size==ref.stored) archive::check_payload(stored,ref);
            else {
                archive::expand_chunk(stored,ref,scratch.data());
                stored=Text(scratch.data(),ref.size);
            }
            if (first) archive::check_graph_header(stored);
            first=false;
        }
    }
}

// Never replace a previous generation while preparing a fresh archive.
// Existing archives validate all live bytes before claiming the writer slot.
ArchiveStats archive_write(const fs::path& path,std::span<const ArchiveSource> files,uint64_t expected) {
    auto inputs=archive::order(files);
    if (expected) {
        archive::Handle file(path,O_RDWR);
        return archive::Appender(file,false,expected,path).publish(inputs);
    }
    if (fs::exists(fs::symlink_status(path))) throw std::runtime_error("archive already exists");
    archive::Stage stage(path);
    archive::Handle file(stage.ready(),O_RDWR|O_CREAT|O_EXCL);
    auto stats=archive::Appender(file,true,0).publish(inputs);
    stage.publish(path);
    return stats;
}

// Connect the validated overlay and its pinned extent table under the
// same writer lock used by the ordinary archive publication path.
ArchiveStats ArchiveSession::publish_delta(const fs::path& path,std::span<const ArchiveSource> files) const {
    auto inputs=archive::order(files);
    archive::Handle file(path,O_RDWR);
    const auto& state=*view->state;
    archive::Appender writer(file,false,state.stats.generation,path);
    return writer.publish_delta(inputs,changes,state.files,state.root,state.identity);
}

// Copy only live artifacts. The pinned byte source is independent of any
// newer generation published while validation and compaction are running.
ArchiveStats archive_compact(const ArchiveView& view,const fs::path& target) {
    if (fs::exists(fs::symlink_status(target))) throw std::runtime_error("archive already exists");
    validate_archive(view);
    archive::Stage stage(target);
    archive::Handle file(stage.ready(),O_RDWR|O_CREAT|O_EXCL);
    auto stats=archive::Appender(file,true,0).compact(view.state->mapping,view.state->files);
    stage.publish(target);
    return stats;
}

ArchiveStats archive_compact(const fs::path& source,const fs::path& target) {
    return archive_compact(ArchiveView(source),target);
}

// Pin before dispatch so the caller can append immediately after return.
// Exceptions travel through the future. Publication is exclusive even if
// another process creates the destination while this task is running.
std::future<ArchiveStats> archive_compact_async(const fs::path& source,const fs::path& target) {
    return std::async(std::launch::async,[view=ArchiveView(source),target] {
        return archive_compact(view,target);
    });
}
}
