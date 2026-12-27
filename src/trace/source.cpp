#include "source.hpp"
#include "persistence.hpp"
#include "archive_session.hpp"
#include "source_encoding.hpp"
#include "storage/page_reader.hpp"
#include <array>
#include <cerrno>
#include <fcntl.h>
#include <future>
#include <optional>
#include <sys/stat.h>
#include <unistd.h>

namespace ct::trace {
namespace {
// Validate even for IDE providers. No callback gets a path outside the index.
void validate_path(Text path) {
    check_utf8(path);
    if (path.size()>4096 || !path.ends_with(".cs") || path.find('\\')!=Text::npos ||
        path.find('\0')!=Text::npos)
        throw std::invalid_argument("expected a relative C# path");
    for (;;) {
        auto slash=path.find('/');
        auto part=path.substr(0,slash);
        if (part.empty() || part=="." || part=="..")
            throw std::invalid_argument("invalid flow source path");
        if (slash==Text::npos) return;
        path.remove_prefix(slash+1);
    }
}

// Resolve each component against a pinned descriptor. Checking a canonical
// path before opening it would race a concurrent directory replacement.
struct Descriptor {
    int fd=-1;
    Descriptor()=default;
    Descriptor(const Descriptor&)=delete;
    ~Descriptor() { if (fd>=0) close(fd); }

    void open_child(int parent,const std::string& name,bool directory) {
        int flags=O_RDONLY|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC;
        if (directory) flags|=O_DIRECTORY;
        int next=openat(parent,name.c_str(),flags);
        if (next<0) throw std::system_error(errno,std::generic_category(),"open source "+name);
        if (fd>=0) close(fd);
        fd=next;
    }

    // Never wait on a pipe or allocate from an unbounded file size.
    std::string contents(Text path) const {
        struct stat info{};
        if (fstat(fd,&info) || !S_ISREG(info.st_mode) || info.st_size<0)
            throw std::runtime_error("expected regular source file: "+std::string(path));
        if (uint64_t(info.st_size)>encoding::max_bytes)
            throw std::length_error("source exceeds 16 MiB");
        std::string bytes(size_t(info.st_size)+1,'\0');
        size_t used=0;
        while (used<bytes.size()) {
            auto count=read(fd,bytes.data()+used,bytes.size()-used);
            if (count<0 && errno==EINTR) continue;
            if (count<0) throw std::system_error(errno,std::generic_category(),"read source");
            if (!count) break;
            used+=size_t(count);
        }
        if (used!=size_t(info.st_size))
            throw std::runtime_error("source changed while reading: "+std::string(path));
        bytes.resize(used);
        return bytes;
    }
};

// Match the C# branch of pipeline/input.cpp before computing the manifest hash.
void decode(File& file) {
    auto& text=file.text;
    if (text.size()>encoding::max_bytes) throw std::length_error("source exceeds 16 MiB");
    encoding::decode(text);
    for (auto i=text.find('\r');i!=Text::npos;i=text.find('\r',i+1))
        if (i+1==text.size() || text[i+1]!='\n') text[i]='\n';
    if (text.find('\0')!=Text::npos) throw std::invalid_argument("binary source");
    check_utf8(text);
}

// Count reserved slots and string payloads, conservatively charging inline
// strings too. This bounds retained cache payload, not active query memory.
size_t charge(const FileFacts& file) {
    size_t bytes=sizeof(file)+file.methods.capacity()*sizeof(Method);
    bytes+=(file.points.capacity()+file.owners.capacity())*sizeof(Cursor);
    bytes+=file.receivers.capacity()*sizeof(Id);
    for (const auto& method:file.methods) {
        bytes+=method.values.capacity()*sizeof(Value)+method.links.capacity()*sizeof(Link);
        bytes+=(method.parameters.capacity()+method.returns.capacity())*sizeof(Id);
        bytes+=method.calls.capacity()*sizeof(Invocation)+method.exits.capacity()*sizeof(ExitMember);
        bytes+=method.arrayType.capacity()+method.owner.capacity();
        bytes+=(method.reads.capacity()+method.initializers.capacity()+method.ensures.capacity())*sizeof(Id);
        for (const auto& value:method.values) bytes+=value.name.capacity()+value.path.capacity();
        for (const auto& link:method.links) bytes+=link.relation.capacity();
        for (const auto& call:method.calls) {
            bytes+=call.args.capacity()*sizeof(Argument)+call.receiver.capacity();
            for (const auto& arg:call.args) bytes+=arg.name.capacity();
        }
    }
    return bytes;
}
}

// One occurrence can be both the result of an inner call and an argument
// to its parent. Link both roles without conflating the two invocations.
void FileFacts::index() {
    size_t count=0;
    for (const auto& m:methods) count+=m.values.size();
    points.reserve(count);
    owners.reserve(methods.size());
    for (Id n=0;n<methods.size();++n) {
        auto& m=methods[n];
        auto original=Id(m.values.size());
        persistence_candidates(m);
        owners.push_back({m.pos,n,none});
        // Prefer the synthetic write at a sink cursor. Preserve the call's
        // actual result as a separate occurrence for method resolution.
        for (Id i=original;i<m.values.size();++i) points.push_back({m.values[i].pos,n,i});
        for (Id i=0;i<original;++i) {
            points.push_back({m.values[i].pos,n,i});
            if (m.values[i].instanceRead) m.reads.push_back(i);
        }
        if (!m.owner.empty() && (m.constructor || !m.reads.empty())) receivers.push_back(n);
        // Prepend backwards to preserve extraction order in both lists.
        for (Id i=Id(m.links.size());i;) {
            auto& link=m.links[--i];
            auto& from=m.values[link.from];
            auto& to=m.values[link.to];
            if (link.relation=="member-state" || link.relation=="after-call") to.memberInputs=true;
            if (link.relation=="after-call" || link.relation=="after-member") from.postCallUses=true;
            link.nextInput=to.input;
            link.nextOutput=from.output;
            to.input=from.output=i;
        }
        for (Id i=0;i<m.calls.size();++i) {
            auto& call=m.calls[i];
            if (call.result!=none) m.values[call.result].resultOf=i;
            if (call.created!=none) m.values[call.created].createdBy=i;
            if (call.receiverValue!=none) m.values[call.receiverValue].receiverOf=i;
            for (Id j=0;j<call.args.size();++j) {
                if (call.args[j].value==none) continue;
                auto& v=m.values[call.args[j].value];
                v.argumentOf=i;
                v.argument=j;
            }
        }
    }
    auto order=[](const Cursor& a,const Cursor& b){return a.pos<b.pos;};
    std::stable_sort(points.begin(),points.end(),order);
    std::stable_sort(owners.begin(),owners.end(),order);
}

Loader directory_loader(const fs::path& root) {
    auto base=std::make_shared<Descriptor>();
    base->open_child(AT_FDCWD,root.string(),true);
    return [base](Text path) {
        validate_path(path);
        Descriptor file;
        Text rest=path;
        int parent=base->fd;
        for (;;) {
            auto slash=rest.find('/');
            file.open_child(parent,std::string(rest.substr(0,slash)),slash!=Text::npos);
            if (slash==Text::npos) return file.contents(path);
            parent=file.fd;
            rest.remove_prefix(slash+1);
        }
    };
}

// Own the validated graph and the data needed for lazy C# source reads.
struct Source::Impl {
    Options options;
    std::vector<std::string> pageKeys;
    storage::Spool spool;
    Loader read;
    size_t parsed=0,clock=0,retained=0;
    struct Entry {
        std::shared_ptr<const FileFacts> facts;
        size_t bytes,last;
    };
    std::map<std::string,Entry,std::less<>> cache;
    struct DirectoryRow {
        uint64_t fingerprint;
        Id first,count;
    };
    std::map<std::string,DirectoryRow,std::less<>> documented;

    // The native reader checks graph and sidecar identities before any source
    // can be requested. Mappings own the archive generation after open.
    Impl(const fs::path& snapshot,Loader loader):read(std::move(loader)) {
        if (!read) throw std::invalid_argument("missing flow reader");
        options.previous=snapshot;
        constexpr auto required="trace requires a native --incremental snapshot";
        if (fs::is_regular_file(fs::symlink_status(snapshot))) {
            ArchiveView view(snapshot);
            if (!view.contains("facts.cti")) throw std::invalid_argument(required);
            ArchiveSession session(&view,snapshot);
            storage::load_cache(options,spool,storage::CacheUse::inspect);
        } else {
            if (!fs::is_regular_file(snapshot/"facts.cti")) throw std::invalid_argument(required);
            storage::load_cache(options,spool,storage::CacheUse::inspect);
        }
        if (!options.incremental) throw std::invalid_argument(required);
        if (options.documentation) index_documented();
        else if (options.semantic) storage::restore_settings(spool);
        release_validation_buffers();
    }

    // Drop sidecars after validation and project restoration. Documented rows
    // own their paths. Lazy lookups still need symbols and the page boundaries.
    void release_validation_buffers() {
        if (options.documentation) {
            spool.pages.clear();
            spool.directory={};
            spool.symbols.reset();
            spool.docs.reset();
        } else {
            // Each last key borrows facts.cti. Reserve once so even short
            // strings keep a stable address for the lifetime of the spool.
            pageKeys.reserve(spool.pages.size());
            for (auto& page:spool.pages) {
                pageKeys.emplace_back(page.last);
                page.last=pageKeys.back();
            }
        }
        spool.bindings.reset();
        spool.languageManifest.reset();
        spool.records={};
        spool.frames={};
        spool.cache.reset();
    }

    // Documentation lengths share a sequential stream with no page restart
    // offsets. Read its directory once, retaining only C# hashes and projects.
    void index_documented() {
        Reader rows{spool.directory},docs{spool.docs->view()};
        std::string previous;
        size_t base=0;
        for (size_t n=0;n<spool.cached_files;++n) {
            auto name=SymbolIndex::path(rows,previous);
            if (name<=previous) throw std::runtime_error("unordered file directory");
            storage::Unit unit;
            storage::read_summary(unit,rows,docs,base,options.semantic,spool.relative);
            if (unit.count>spool.graph->size()-base) throw std::runtime_error("bad file ordinal");
            base+=unit.count;
            if (name.ends_with(".cs"))
                documented.emplace_hint(documented.end(),name,DirectoryRow{unit.fingerprint,unit.base,unit.count});
            if (options.semantic && !project_provider(name).empty())
                spool.context.restore(name,storage::declarations_only(name,unit,*spool.graph).modules);
            previous=std::move(name);
        }
        rows.end();
        docs.end();
        if (base!=spool.graph->size()) throw std::runtime_error("incomplete file directory");
    }

    // A normal lookup decodes at most one group of 64 directory entries.
    DirectoryRow directory_row(Text path) const {
        if (options.documentation) {
            auto row=documented.find(path);
            if (row!=documented.end()) return row->second;
        } else {
            auto page=std::lower_bound(spool.pages.begin(),spool.pages.end(),path,
                [](const storage::FilePage& p,Text name){ return p.last<name; });
            if (page!=spool.pages.end()) {
                std::optional<DirectoryRow> found;
                storage::visit_page(spool,page-spool.pages.begin(),options.semantic,
                    [&](Text name,const storage::Unit& unit) {
                        if (name==path) found=DirectoryRow{unit.fingerprint,unit.base,unit.count};
                    });
                if (found) return *found;
            }
        }
        throw std::invalid_argument("source absent from snapshot: "+std::string(path));
    }

    // Follow semantic_scan's precedence and conversion of NAME=value.
    std::vector<std::string> defines(Text path) const {
        if (!options.semantic) return options.defines;
        auto symbols=spool.context.select(path).defines;
        symbols.insert(symbols.end(),options.defines.begin(),options.defines.end());
        for (auto& name:symbols)
            if (auto pos=name.find('=');pos!=Text::npos) name.resize(pos);
        return symbols;
    }

    // A worker receives decoded, fingerprint-verified bytes and its own
    // preprocessor settings. It never touches the session or its callbacks.
    struct Input {
        File file;
        DirectoryRow row;
        std::vector<std::string> symbols;
        std::vector<Pos> resolvedHelpers;

        std::shared_ptr<const FileFacts> parse() const {
            auto facts=std::make_shared<FileFacts>(extract_cs(file,symbols,resolvedHelpers));
            facts->first=row.first;
            facts->count=row.count;
            facts->index();
            return facts;
        }
    };

    // Resolve framework lookalikes before starting parse workers. Keep only
    // the few positions where project code overrides a lexical shortcut.
    std::vector<Pos> resolved_helpers(Text text,const DirectoryRow& row) const {
        if (text.find("FromResult")==Text::npos && text.find("ThrowIfNull")==Text::npos &&
            (text.find("Task")==Text::npos || text.find("Run")==Text::npos)) return {};
        std::vector<Pos> sites;
        const auto& graph=*spool.graph;
        for (Id i=0;i<row.count;++i) {
            auto node=graph.node(row.first+i);
            for (Id j=0;j<node.count;++j) {
                auto call=graph.call(node.first+j);
                if (call.target==unknown) continue;
                auto name=graph.text(call.name);
                if (name=="FromResult" || name=="ThrowIfNull" || name=="Run")
                    sites.push_back({call.line,call.column});
            }
        }
        std::sort(sites.begin(),sites.end());
        return sites;
    }

    Input prepare(Text path) const {
        validate_path(path);
        auto row=directory_row(path);
        File file{std::string(path),read(path)};
        decode(file);
        if (storage::hash(file.text)!=row.fingerprint)
            throw std::runtime_error("stale source differs from snapshot: "+file.path);
        auto resolved=resolved_helpers(file.text,row);
        return {std::move(file),row,defines(path),std::move(resolved)};
    }

    // Evict only the session reference. In-flight traversals hold shared pins.
    void remember(Text path,std::shared_ptr<const FileFacts> facts) {
        ++parsed;
        constexpr size_t limit=32u<<20;
        auto bytes=charge(*facts);
        if (bytes>limit) return;
        while (cache.size()>=128 || retained+bytes>limit) {
            auto oldest=std::min_element(cache.begin(),cache.end(),[](const auto& a,const auto& b) {
                return a.second.last<b.second.last;
            });
            retained-=oldest->second.bytes;
            cache.erase(oldest);
        }
        cache.emplace(std::string(path),Entry{std::move(facts),bytes,++clock});
        retained+=bytes;
    }
};

Source::Source(const fs::path& snapshot,Loader read)
    :impl(std::make_unique<Impl>(snapshot,std::move(read))) {}
Source::~Source()=default;
const Snapshot& Source::graph() const { return *impl->spool.graph; }
size_t Source::parsed() const { return impl->parsed; }

// Compare decoded input against the pinned snapshot before publishing facts.
// Neither failed reads nor stale results enter the session cache.
std::shared_ptr<const FileFacts> Source::load(Text path) {
    auto hit=impl->cache.find(path);
    if (hit!=impl->cache.end()) {
        hit->second.last=++impl->clock;
        return hit->second.facts;
    }
    auto facts=impl->prepare(path).parse();
    impl->remember(path,facts);
    return facts;
}

// Overlap independent root parses with the next read. A group of three has
// at most two asynchronous workers. Very large inputs run alone. Futures own
// their buffers and join on destruction, including on error or cancellation.
std::vector<std::shared_ptr<const FileFacts>> Source::load_roots(const std::vector<Text>& paths) {
    using Pin=std::shared_ptr<const FileFacts>;
    std::vector<Pin> pins(paths.size());
    std::array<std::future<Pin>,2> jobs;
    size_t pending=0;
    auto finish=[&](size_t end) {
        for (size_t j=0;j<pending;++j) {
            auto index=end-pending+j;
            pins[index]=jobs[j].get();
            impl->remember(paths[index],pins[index]);
        }
        pending=0;
    };
    for (size_t i=0;i<paths.size();++i) {
        auto path=paths[i];
        if (impl->cache.contains(path)) {
            finish(i);
            pins[i]=load(path);
            continue;
        }
        auto input=impl->prepare(path);
        auto size=input.file.text.size();
        bool large=size>256*1024;
        if (!large && size>=4096 && i+1<paths.size() && pending<jobs.size()) {
            jobs[pending++]=std::async(std::launch::async|std::launch::deferred,
                                       &Impl::Input::parse,std::move(input));
            continue;
        }
        if (large) finish(i);
        pins[i]=input.parse();
        finish(i);
        impl->remember(path,pins[i]);
    }
    return pins;
}
}
