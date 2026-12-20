#include "archive_session.hpp"
#include "profile_store.hpp"
#include <algorithm>
#include <tuple>

namespace ct {
ArchiveDelta::ArchiveDelta(const ArchiveView* view,std::string file,Borrowed prior)
    :source(view),name(std::move(file)),base(std::move(prior)) {
    if (source && source->contains(name)) original=source->size(name);
}

// Borrow a validated mapping while a decoder still needs it. Once that
// decoder exits, fall back to the pinned view without extending its RAM use.
void ArchiveDelta::read_prior(size_t offset,char* dst,size_t count) const {
    if (auto bytes=base.lock()) {
        if (offset>bytes->size() || count>bytes->size()-offset)
            throw std::logic_error("invalid prior range");
        std::memcpy(dst,bytes->data()+offset,count);
    } else source->read(name,offset,dst,count);
}

// Keep the first page until finish supplies the final checksum. Compare
// completed pages by contents so a digest collision cannot hide a change.
void ArchiveDelta::append(const char* data,size_t count) {
    // An encoder can forward a whole run straight from the pinned mapping.
    // Identity at the same logical offset proves equality without a scan.
    auto pinned=count>=page ? base.lock() : nullptr;
    while (count) {
        size_t index=length/page;
        if (pinned && length && length%page==0 && count>=page &&
            length<=pinned->size() && count<=pinned->size()-length &&
            data==pinned->data()+length) {
            auto skip=count-count%page;
            length+=skip;
            data+=skip;
            count-=skip;
            continue;
        }
        // Bypass map allocation for large unchanged runs from the encoders.
        if (length && length%page==0 && count>=page && length+page<=original) {
            std::array<char,8*page> prior;
            size_t n=std::min({prior.size(),count,original-length})/page*page;
            read_prior(length,prior.data(),n);
            for (size_t pos=0;pos<n;pos+=page)
                if (std::memcmp(prior.data()+pos,data+pos,page))
                    dirty.emplace(index+pos/page,std::string(data+pos,page));
            length+=n;
            data+=n;
            count-=n;
            continue;
        }
        auto& row=dirty[index];
        if (row.empty()) row.reserve(page);
        auto n=std::min(page-row.size(),count);
        row.append(data,n);
        data+=n;
        count-=n;
        length+=n;
        if (index && row.size()==page && length<=original) {
            std::array<char,page> prior;
            read_prior(length-page,prior.data(),page);
            if (!std::memcmp(row.data(),prior.data(),page)) dirty.erase(index);
        }
    }
}

// Sparse patches arrive sorted and never overlap. A partial page must keep
// its untouched prefix and suffix, including earlier edits in the same page.
void ArchiveDelta::overwrite(size_t offset,Text bytes) {
    while (!bytes.empty()) {
        auto index=offset/page;
        auto start=index*page;
        auto size=std::min(page,original-start);
        auto inside=offset-start;
        auto count=std::min(size-inside,bytes.size());
        auto [it,fresh]=dirty.try_emplace(index);
        auto& row=it->second;
        if (fresh) {
            row.resize(size);
            read_prior(start,row.data(),size);
        }
        if (std::memcmp(row.data()+inside,bytes.data(),count))
            std::memcpy(row.data()+inside,bytes.data(),count);
        else if (fresh) dirty.erase(it);
        bytes.remove_prefix(count);
        offset+=count;
    }
}

// Compare the final short page and the deferred header to the same revision.
WriteStats ArchiveDelta::finish(Text header) {
    if (header.size()>std::min(length,page)) throw std::logic_error("invalid archive header");
    if (!header.empty()) dirty.at(0).replace(0,header.size(),header);
    WriteStats stats{length,0,0,false};
    for (auto it=dirty.begin();it!=dirty.end();) {
        auto& [i,bytes]=*it;
        if ((!i || bytes.size()<page) && i*page+bytes.size()<=original) {
            std::array<char,page> prior;
            read_prior(i*page,prior.data(),bytes.size());
            if (!std::memcmp(prior.data(),bytes.data(),bytes.size())) {
                it=dirty.erase(it);
                continue;
            }
        }
        stats.written+=bytes.size();
        ++stats.blocks;
        ++it;
    }
    return stats;
}

// Coalesce unchanged runs across page boundaries into one range request.
void ArchiveDelta::read(uint64_t offset,char* dst,size_t count) const {
    if (offset>length || count>length-offset) throw std::runtime_error("invalid overlay range");
    auto it=dirty.lower_bound(offset/page);
    while (count) {
        size_t n=count;
        if (it!=dirty.end() && it->first==offset/page) {
            n=std::min<size_t>(n,it->second.size()-offset%page);
            std::memcpy(dst,it->second.data()+offset%page,n);
            ++it;
        } else {
            if (it!=dirty.end()) n=std::min<size_t>(n,it->first*page-offset);
            if (!source) throw std::logic_error("missing archive origin");
            read_prior(offset,dst,n);
        }
        offset+=n;
        count-=n;
        dst+=n;
    }
}

// Legacy graph and index codecs borrow contiguous byte views. Hold each
// buffer only while its consumers are alive, outside the decoded page cache.
std::shared_ptr<const std::string> ArchiveDelta::mapping() {
    if (auto live=mapped.lock()) return live;
    if (length==original && dirty.empty()) {
        if (auto prior=base.lock()) return prior;
    }
    auto bytes=std::make_shared<std::string>(length,'\0');
    read(0,bytes->data(),length);
    mapped=bytes;
    return bytes;
}

// The final page may end before its former boundary when a file shrinks.
bool ArchiveDelta::unchanged(uint64_t offset,size_t count) const {
    if (!count || offset>original || count>original-offset) return false;
    auto it=dirty.lower_bound(offset/page);
    return it==dirty.end() || it->first*page>=offset+count;
}

ArchiveSource ArchiveDelta::artifact() const {
    return {name,length,[this](uint64_t pos,char* dst,size_t n){ read(pos,dst,n); }};
}

thread_local ArchiveSession* ArchiveSession::active=nullptr;
ArchiveSession::ArchiveSession(const ArchiveView* source,const fs::path& path)
    :prior(active),view(source),input(path),output(path/".next") { active=this; }
ArchiveSession::~ArchiveSession() { active=prior; }
bool ArchiveSession::writing(const fs::path& folder) { return active && active->output==folder; }

// Route only exact transaction destinations. An ordinary directory operation
// in the same thread must keep its normal exclusive-create semantics.
ArchiveDelta* ArchiveSession::start(const fs::path& path) {
    if (!active || !writing(path.parent_path())) return nullptr;
    auto name=path.filename().string();
    auto [slot,fresh]=active->changes.try_emplace(name,active->view,name,active->cache[name]);
    if (!fresh) throw std::logic_error("duplicate archive artifact");
    return &slot->second;
}

// Graph decoders keep the pinned input alive independently of this thread.
// An unpublished overlay stays local to the owning transaction.
ArchiveSource ArchiveSession::ranges(const fs::path& file) {
    if (!active) return {};
    auto folder=file.parent_path();
    auto name=file.filename().string();
    if (writing(folder)) return active->changes.at(name).artifact();
    if (active->input!=folder || !active->view) return {};
    auto view=*active->view;
    return {name,view.size(name),[view,name](uint64_t offset,char* dest,size_t count) {
        view.read(name,offset,dest,count);
    }};
}

// Restrict snapshot mappings to this session's pinned generation or overlay.
std::shared_ptr<const std::string> ArchiveSession::open(const fs::path& path) {
    if (!active) return {};
    auto folder=path.parent_path();
    auto name=path.filename().string();
    if (writing(folder)) return active->changes.at(name).mapping();
    if (active->input!=folder || !active->view) return {};
    auto& slot=active->cache[name];
    if (auto bytes=slot.lock()) return bytes;
    auto bytes=std::make_shared<const std::string>(active->view->materialize(name));
    slot=bytes;
    return bytes;
}

namespace {
// Check graph and evidence together before publishing a generation.
void validate_files(const fs::path& folder,bool profilePresent) {
    Snapshot graph(folder);
    graph.verify();
    if ((graph.metadata().find(R"("probabilistic":true)")!=Text::npos)!=profilePresent)
        throw std::runtime_error("archive profile mismatch");
    if (profilePresent) profile::verify(folder,graph);
}
}

void validate_archive(const ArchiveView& view) {
    ArchiveSession session(&view,".ct-pinned");
    validate_files(".ct-pinned",view.contains("profile.ctp"));
}

// Canonicalize edits before acquiring a writer lock. Untouched artifacts
// have no dirty entries and their chunks can be forwarded by descriptor.
ArchiveStats archive_patch(const fs::path& path,const ArchiveView& pinned,std::span<const ArchivePatch> edits) {
    std::vector<ArchivePatch> sorted(edits.begin(),edits.end());
    for (const auto& edit:sorted) {
        auto size=pinned.size(edit.name);
        if (edit.bytes.empty() || edit.offset>size || edit.bytes.size()>size-edit.offset)
            throw std::invalid_argument("invalid archive patch range");
    }
    std::sort(sorted.begin(),sorted.end(),[](const ArchivePatch& a,const ArchivePatch& b) {
        return std::tie(a.name,a.offset)<std::tie(b.name,b.offset);
    });
    ArchiveSession session(&pinned,path);
    for (const auto& name:pinned.names()) {
        auto delta=ArchiveSession::start(session.next()/name);
        delta->length=delta->original;
        uint64_t end=0;
        for (const auto& edit:sorted) {
            if (edit.name!=name) continue;
            if (edit.offset<end) throw std::invalid_argument("overlapping archive patches");
            delta->overwrite(edit.offset,edit.bytes);
            end=edit.offset+edit.bytes.size();
        }
    }
    return session.publish(path);
}

// The writer rechecks the generation under lock before appending new chunks.
ArchiveStats ArchiveSession::publish(const fs::path& path) {
    validate_files(output,changes.contains("profile.ctp"));
    std::vector<ArchiveSource> files;
    for (auto& [name,delta]:changes) files.push_back(delta.artifact());
    return view ? publish_delta(path,files) : archive_write(path,files,0);
}
}
