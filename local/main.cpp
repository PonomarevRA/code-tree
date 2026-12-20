#include "languages/plugins.hpp"
#include "release.hpp"
#include "source_encoding.hpp"
#include "structure_flags.hpp"
#include "changes.hpp"
#include "watch.hpp"
#include "syntax.hpp"
#include <cstdio>
#include <charconv>
#include <iostream>
#include <optional>

namespace ct::local {
namespace {
constexpr Text usage="code-tree-local ROOT SNAPSHOT [--session] [--poll] [--auto] [--structure[=BLOCKS]] [--docs] [--incremental] [--infer] [--cache-mib 0..64] [--no-method-cache] [--max-tree-mib 0..64] [--grammar-pack FILE] [--plugin LIB ...] [--grammar .suffix=FILE ...] [--define NAME[=N]]";
struct LocalOptions {
    Options ingest;
    bool interactive=false,pollOnly=false,automatic=false,reuse=true;
    size_t limit=2u<<20,maxTree=64u<<20;
};

class Session {
    fs::path root;
    Inventory state;
    Parser parser;
    Options options;
    bool pollOnly;
public:
    // Retain source buffers only for an interactive session.
    Session(fs::path dir,LocalOptions config)
        :root(std::move(dir)),parser(config.interactive?config.limit:0,config.reuse,config.maxTree,config.automatic),
         options(std::move(config.ingest)),pollOnly(config.pollOnly) {
        options.semantic=options.index=true;
        options.syntax=&parser;
    }

    // Advance the working revision only after successful atomic publication.
    void publish(const fs::path& destination,Changes& input,Text backend={},Text wake={}) {
        parser.metrics={};
        Activity activity;
        try {
            activity=ingest([&](Change& item){return input.next(item);},destination,options);
        } catch (...) {
            // An aborted update may have parsed uncommitted bytes.
            parser.clear();
            throw;
        }
        for (auto& name:state.indexed)
            if (!input.current.indexed.contains(name)) parser.forget(name);
        state=std::move(input.current);
        options.previous=destination;
        options.defines.clear();
        report(destination,input,activity,backend,wake);
    }

    // Keep syntax parsing, fact reuse, and notification counters distinct.
    void report(const fs::path& destination,const Changes& input,const Activity& activity,Text backend,Text wake) const {
        const auto& m=parser.metrics;
        std::cout<<R"({"parsed":)"<<activity.parsed<<R"(,"deleted":)"<<activity.deleted
                 <<R"(,"decodedFiles":)"<<activity.decodedFiles<<R"(,"summaryFiles":)"<<activity.summaryFiles
                 << R"(,"bindingLookups":)" << activity.bindingLookups
                 << R"(,"selective":)" << (activity.selective?"true":"false")
                 << R"(,"patched":)" << (activity.patched?"true":"false")
                 << R"(,"callBlocks":)" << activity.callBlocks
                 << R"(,"nodeBlocks":)" << activity.nodeBlocks
                 << R"(,"reverseBlocks":)" << activity.reverseBlocks
                 << R"(,"locationBlocks":)" << activity.locationBlocks
                 <<R"(,"reusedRecords":)"<<activity.reusedRecords
                 <<R"(,"fastUpdate":)"<<(activity.fastUpdate?"true":"false")
                 <<R"(,"reused":)"<<activity.reused<<R"(,"full":)"<<m.full
                 <<R"(,"incremental":)"<<m.incremental<<R"(,"hits":)"<<m.hits
                 <<R"(,"fallback":)"<<m.fallback<<R"(,"oversized":)"<<m.oversized<<R"(,"syntaxErrors":)"<<m.errors
                 <<R"(,"added":)"<<m.added<<R"(,"evictions":)"<<m.evictions
                 <<R"(,"cached":)"<<parser.cached()<<R"(,"sourceBytes":)"<<parser.retained()
                 <<R"(,"walked":)"<<(input.walked?"true":"false")
                 <<R"(,"filesRead":)"<<input.reads<<R"(,"bytesRead":)"<<input.bytes
                 <<R"(,"methodsAnalyzed":)"<<m.methods.analyzed<<R"(,"methodsReused":)"<<m.methods.reused
                 <<R"(,"typedAnalyzed":)"<<m.methods.typedAnalyzed<<R"(,"typedReused":)"<<m.methods.typedReused
                 <<R"(,"autoNative":)"<<m.autoNative<<R"(,"autoTree":)"<<m.autoTree
                 <<R"(,"tokensReused":)"<<m.tokensReused<<R"(,"tokensLexed":)"<<m.tokensLexed
                 <<R"(,"lexBytes":)"<<m.lexBytes;
        if (!backend.empty())
            std::cout<<R"(,"watchBackend":)"<<quote(backend)<<R"(,"watchWake":)"<<quote(wake);
        std::cout<<R"(,"parseNs":)"<<m.parse_ns<<R"(,"snapshot":)"<<Snapshot(destination).metadata()<<"}\n";
    }

    // Explicit requests publish immediately, even when no files changed.
    void refresh(const fs::path& destination,bool full=false) {
        Changes input(root,state,options.infer,full,options.languages);
        publish(destination,input);
    }

    // A watch request publishes exactly one revision. An idle session
    // creates no snapshots and does not queue file contents.
    void watch(const fs::path& destination) {
        if (fs::exists(destination) || fs::is_symlink(destination))
            throw std::invalid_argument("output exists");
        std::optional<Watch> monitor(std::in_place,root,state,pollOnly);
        Text wake="pending";
        for (;;) {
            if (pending(root,state)) {
                Changes input(root,state,options.infer,false,options.languages);
                if (!input.empty()) {
                    // Release OS registrations before the potentially long publish.
                    Text backend=monitor->backend();
                    monitor.reset();
                    return publish(destination,input,backend,wake);
                }
                state=std::move(input.current);
                // An empty new directory still needs an inotify descriptor.
                // Register first and recheck to cover the transition window.
                if (input.walked) {
                    monitor.emplace(root,state,pollOnly);
                    continue;
                }
            }
            auto reason=monitor->wait();
            if (reason==Wake::cancelled) {
                std::cout<<R"({"cancelled":true})"<<'\n';
                return;
            }
            wake=reason==Wake::notification?"notification":"timer";
        }
    }

    // Raw previews do not publish a snapshot or suppress future semantic work.
    void inspect(const std::string& name) {
        // Membership excludes absolute names and traversal. Recheck each
        // component in case a file was replaced by a symlink since refresh.
        if (!state.indexed.contains(name)) throw std::invalid_argument("unknown checkout path");
        auto path=root;
        if (fs::is_symlink(path)) throw std::invalid_argument("symlink root");
        for (const auto& part:fs::path(name)) {
            path/=part;
            if (fs::is_symlink(path)) throw std::invalid_argument("symlink input");
        }
        if (!fs::is_regular_file(path)) throw std::invalid_argument("regular file required");
        auto file=read_source(root,name);
        if (provider(name)!="native-blender") {
            encoding::decode(file.text);
            if (file.text.find('\0')!=std::string::npos) throw std::invalid_argument("binary source");
            if (options.infer && !text_candidate(file)) throw std::invalid_argument("binary source");
            check_utf8(file.text);
        }
        parser.metrics={};
        parser.inspect(file,std::cout,options.languages);
        std::cout<<'\n';
    }

    // Commands carry paths only. A failed refresh leaves the last revision usable.
    void run() {
        std::string cmd;
        while (std::getline(std::cin,cmd)) {
            if (cmd=="quit") break;
            try {
                if (cmd.starts_with("inspect ")) inspect(cmd.substr(8));
                else if (cmd.starts_with("refresh ")) refresh(cmd.substr(8));
                else if (cmd.starts_with("rescan ")) refresh(cmd.substr(7),true);
                else if (cmd.starts_with("watch ")) watch(cmd.substr(6));
                else throw std::invalid_argument("expected inspect, refresh, rescan, watch or quit");
            } catch (const std::exception& e) {
                std::cout<<R"({"error":)"<<quote(e.what())<<"}\n";
            }
            std::cout.flush();
        }
    }
};

size_t budget(Text value) {
    size_t n=0;
    auto end=value.data()+value.size();
    auto parsed=std::from_chars(value.data(),end,n);
    if (parsed.ec!=std::errc{} || parsed.ptr!=end || n>64) throw std::invalid_argument("expected 0..64 MiB");
    return n<<20;
}

// One-shot builds retain no trees. A session opts in to a small working set.
void execute(int argc,char** argv) {
    if (argc==2 && Text(argv[1])=="--version") return print_version(std::cout);
    if (argc<3) throw std::invalid_argument(std::string(usage));
    LocalOptions config;
    cli::Plugins plugins;
    bool selected=false;
    for (int i=3;i<argc;++i) {
        Text arg=argv[i];
        if (arg=="--session") config.interactive=true;
        else if (arg=="--plugin" && i+1<argc) config.ingest.languages=plugins.load(argv[++i]);
        else if (arg=="--grammar" && i+1<argc) config.ingest.languages=plugins.guide(argv[++i]);
        else if (arg=="--poll") config.pollOnly=true;
        else if (arg=="--auto") config.automatic=true;
        else if (arg=="--structure" || arg.starts_with("--structure="))
            config.ingest.structure=structure_flags(arg,selected);
        else if (arg=="--docs") config.ingest.documentation=true;
        else if (arg=="--incremental") config.ingest.incremental=true;
        else if (arg=="--grammar-pack" && i+1<argc) load_pack(argv[++i]);
        else if (arg=="--no-method-cache") config.reuse=false;
        else if (arg=="--max-tree-mib" && i+1<argc) config.maxTree=budget(argv[++i]);
        else if (arg=="--infer") config.ingest.infer=true;
        else if (arg=="--cache-mib" && i+1<argc) config.limit=budget(argv[++i]);
        else if (arg=="--define" && i+1<argc) config.ingest.defines.emplace_back(argv[++i]);
        else throw std::invalid_argument(std::string(usage));
    }
    // poll must see pipelined commands, including quit during watch.
    bool interactive=config.interactive;
    if (interactive) std::setvbuf(stdin,nullptr,_IONBF,0);
    Session session(argv[1],std::move(config));
    session.refresh(argv[2]);
    std::cout.flush();
    if (interactive) session.run();
}
}
}

int main(int argc,char** argv) {
    try { ct::local::execute(argc,argv); }
    catch (const std::exception& e) { std::cerr<<e.what()<<'\n'; return 1; }
}
