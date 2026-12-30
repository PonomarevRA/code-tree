#include "languages/plugins.hpp"
#include "contracts/solc.hpp"
#include "release.hpp"
#include "header_flags.hpp"
#include "fragments/request.hpp"
#include <optional>
#include "structure_flags.hpp"
#include "query.hpp"
#include "graph/redundancy.hpp"
#include "graph/motifs.hpp"
#include "graph/proof_slice.hpp"
#include "impact.hpp"
#include "trace.hpp"
#include "impact_changes.hpp"
#include "symbol_index.hpp"
#include "stream.hpp"
#include "profile_store.hpp"
#include "profile/probability.hpp"
#include "archive_cli.hpp"
#include "archive_stats.hpp"
#include "storage/scratch.hpp"
#include <cmath>
#include <clocale>
#include <charconv>
#include <fstream>
#include <iostream>

namespace {
using namespace ct;
constexpr Text usage=R"(code-tree build ROOT SNAPSHOT [--skip-nontext] [--plugin LIB ...] [--grammar .suffix=FILE ...] [--jobs N] [--index] [--incremental [--segmented]] [--docs] [--semantic] [--structure[=BLOCKS]] [--infer] [--probabilistic] [--archive] [--define SYMBOL ...]
code-tree stream SNAPSHOT [--plugin LIB ...] [--grammar .suffix=FILE ...] [--jobs N] [--index] [--incremental [--segmented]] [--docs] [--semantic] [--structure[=BLOCKS]] [--infer] [--probabilistic] [--archive] [--define SYMBOL ...] < frames
code-tree update PREVIOUS SNAPSHOT [--plugin LIB ...] [--grammar .suffix=FILE ...] < changes
code-tree solc INPUT.json OUTPUT.json SNAPSHOT
code-tree solc BUILD-INFO.json SNAPSHOT
code-tree grammar-rules GRAMMAR
code-tree detect-language [--context API] < fragment
code-tree profile SNAPSHOT [--min-confidence 0..1] [--calibration FILE]
code-tree pack SNAPSHOT ARCHIVE
code-tree unpack ARCHIVE SNAPSHOT
code-tree archive-verify ARCHIVE
code-tree VACUUM [FULL] [VERBOSE] [ANALYZE] ARCHIVE [--background STATUS]
code-tree ANALYZE ARCHIVE
code-tree archive-space ARCHIVE
code-tree archive-vacuum ARCHIVE [--auto]
code-tree archive-update ARCHIVE [--plugin LIB ...] [--grammar .suffix=FILE ...] [--autovacuum] < changes
code-tree archive-read ARCHIVE ARTIFACT OFFSET LENGTH
code-tree archive-compact ARCHIVE NEW_ARCHIVE [--background]
code-tree stats|verify|export SNAPSHOT
code-tree input-summary SNAPSHOT
code-tree redundancy SNAPSHOT [--limit N] [--budget N]
code-tree motifs SNAPSHOT [--depth 2..8] [--limit N] [--budget N]
code-tree proof-slice SNAPSHOT [[--] KEY] [--limit N] [--budget N]
code-tree proof-slice SNAPSHOT --batch FILE [--limit N] [--budget N]
code-tree node|stable SNAPSHOT ID
code-tree symbol|callers|callees|tree SNAPSHOT KEY [--limit N]
code-tree search SNAPSHOT KEY [--limit N] [--max-bytes N] [--max-sites N] [--cursor TOKEN]
code-tree changed-files BEFORE AFTER
code-tree impact SNAPSHOT (--file PATH ... | --node ID ...) [--budget N]
code-tree trace SNAPSHOT --source ROOT --at FILE:LINE:COLUMN [--at ...] [--direction backward|forward|both] [--budget N]
code-tree path SNAPSHOT FROM TO [--depth N] [--direction forward|reverse|both] [--budget N] [--max-bytes N] [--max-sites N] [--cursor TOKEN]
)";

// Parse strict decimal integers instead of accepting prefixes or negative limits.
size_t positive(Text value,size_t limit=10000) {
    size_t n=0;
    auto end=value.data()+value.size();
    auto result=std::from_chars(value.data(),end,n);
    if (result.ec!=std::errc{} || result.ptr!=end || !n || n>limit)
        throw std::invalid_argument("expected an integer from 1 to "+std::to_string(limit));
    return n;
}

// Parse the shared page controls exactly once. Leave command-specific
// options for their caller and reject duplicate or empty values there.
bool page_option(QueryPage& page,Text key,Text value) {
    if (key=="--max-bytes" && page.maxBytes==SIZE_MAX) page.maxBytes=positive(value,UINT32_MAX);
    else if (key=="--max-sites" && page.maxSites==SIZE_MAX) page.maxSites=positive(value,UINT32_MAX);
    else if (key=="--cursor" && page.cursor.empty() && !value.empty()) page.cursor=value;
    else return false;
    return true;
}

// Preserve the streaming search response unless the caller opts into pages.
void search_request(const std::vector<Text>& args) {
    if (args.size()<3) throw std::invalid_argument("expected search KEY");
    QueryPage page;
    size_t limit=0;
    for (size_t i=3;i<args.size();i+=2) {
        if (i+1==args.size()) throw std::invalid_argument("missing search option value");
        if (args[i]=="--limit" && !limit) limit=positive(args[i+1]);
        else if (!page_option(page,args[i],args[i+1])) throw std::invalid_argument("invalid search option");
    }
    if (!limit) limit=20;
    Snapshot graph(args[1]);
    if (page.enabled()) search_page(graph,args[2],limit,page,std::cout);
    else query(graph,"search",args[2],"",limit,std::cout);
}

// Parse an optional depth in edges, a global edge budget and the traversal
// direction. Reject repeated options so argument order cannot mask an error.
PathRequest path_request(const std::vector<Text>& args,QueryPage& page) {
    if (args.size()<4) throw std::invalid_argument("expected FROM TO");
    PathRequest request;
    bool depth=false,budget=false,direction=false;
    for (size_t i=4;i<args.size();i+=2) {
        if (i+1==args.size() || args[i+1].empty())
            throw std::invalid_argument("missing path option value");
        auto value=args[i+1];
        if (args[i]=="--depth" && !depth) {
            request.depth=value=="0" ? 0 : positive(value);
            depth=true;
        } else if (args[i]=="--budget" && !budget) {
            request.budget=positive(value);
            budget=true;
        } else if (args[i]=="--direction" && !direction) {
            if (value=="reverse") request.direction=PathDirection::reverse;
            else if (value=="both") request.direction=PathDirection::both;
            else if (value!="forward") throw std::invalid_argument("invalid path direction");
            direction=true;
        } else if (!page_option(page,args[i],value)) throw std::invalid_argument("invalid path option");
    }
    return request;
}

// Keep selector bytes intact apart from LF or CRLF delimiters. Reading the
// list first lets the graph scan resolve only names requested by this batch.
std::vector<std::string> proof_targets(Text path) {
    std::ifstream input(fs::path(path),std::ios::binary);
    if (!input) throw std::invalid_argument("cannot open proof batch file");
    std::vector<std::string> targets;
    std::string line;
    while (std::getline(input,line)) {
        if (!input.eof() && !line.empty() && line.back()=='\r') line.pop_back();
        if (line.empty() || line.find('\0')!=std::string::npos)
            throw std::invalid_argument("invalid proof target at line "+std::to_string(targets.size()+1));
        targets.push_back(std::move(line));
    }
    if (input.bad() || !input.eof()) throw std::runtime_error("cannot read proof batch file");
    if (targets.empty()) throw std::invalid_argument("empty proof batch file");
    return targets;
}

// Share the strict option syntax across the graph reports. A proof slice can
// emit all its nodes and edges, so its detail limit can exceed the example cap.
// Only motifs accepts a depth for its paired neighborhood and path searches.
void graph_report(const std::vector<Text>& args) {
    RedundancyRequest request;
    const auto command=args[0];
    Text target,batch;
    size_t i=2;
    if (command=="proof-slice" && i<args.size()) {
        // "--" quotes even a name equal to an option.
        if (args[i]=="--batch") {
            if (++i==args.size() || args[i].empty())
                throw std::invalid_argument("missing proof batch file");
            batch=args[i++];
        } else if (args[i]!="--limit" && args[i]!="--budget") {
            if (args[i]=="--") ++i;
            if (i==args.size() || args[i].empty())
                throw std::invalid_argument("missing proof target");
            target=args[i++];
        }
    }
    size_t depth=0;
    bool limit=false,budget=false;
    for (;i<args.size();i+=2) {
        if (i+1==args.size()) throw std::invalid_argument("missing graph option value");
        if (args[i]=="--limit" && !limit) {
            request.limit=positive(args[i+1],command=="proof-slice" ? 1000000 : 10000);
            limit=true;
        } else if (args[i]=="--budget" && !budget) {
            request.budget=positive(args[i+1],UINT32_MAX);
            budget=true;
        } else if (command=="motifs" && args[i]=="--depth" && !depth) {
            depth=positive(args[i+1],maxMotifDepth);
            if (depth<2) throw std::invalid_argument("motifs depth must be 2..8");
        } else throw std::invalid_argument("invalid graph option");
    }
    Snapshot graph(args[1]);
    if (!batch.empty())
        return proof_slices(graph,proof_targets(batch),request.limit,request.budget,std::cout);
    if (command=="proof-slice")
        return proof_slice(graph,target,request.limit,request.budget,std::cout);
    if (command=="motifs")
        return motifs(graph,request.limit,request.budget,std::cout,depth ? depth : 2);
    redundancy(graph,request,std::cout);
}

// Counters describe payload writes, excluding filesystem metadata.
std::string io(const WriteStats& stats) {
    return std::string(R"({"cloned":)")+(stats.cloned?"true":"false")+
           R"(,"bytes":)"+std::to_string(stats.size)+
           R"(,"written":)"+std::to_string(stats.written)+
           R"(,"blocks":)"+std::to_string(stats.blocks)+"}";
}

// Accept repeated roots in one coordinate system and one bounded edge budget.
ImpactRequest impact_request(const std::vector<Text>& args) {
    ImpactRequest request;
    bool budget=false;
    for (size_t i=2;i<args.size();i+=2) {
        if (i+1==args.size() || args[i+1].empty())
            throw std::invalid_argument("missing impact option value");
        Text value=args[i+1];
        if (args[i]=="--file") request.files.push_back(value);
        else if (args[i]=="--node") request.nodes.push_back(value);
        else if (args[i]=="--budget" && !budget) {
            request.budget=positive(value,100000);
            budget=true;
        } else throw std::invalid_argument("invalid impact option");
    }
    return request;
}

// Accept a cursor inside an identifier, including a point on a null check.
void trace_values(const std::vector<Text>& args) {
    trace::Request request;
    Text root;
    bool direction=false,budget=false;
    for (size_t i=2;i<args.size();i+=2) {
        if (i+1==args.size() || args[i+1].empty())
            throw std::invalid_argument("missing trace option value");
        auto value=args[i+1];
        if (args[i]=="--source" && root.empty()) root=value;
        else if (args[i]=="--at") request.points.emplace_back(value);
        else if (args[i]=="--direction" && !direction) {
            if (value=="forward") request.direction=trace::Direction::forward;
            else if (value=="both") request.direction=trace::Direction::both;
            else if (value!="backward") throw std::invalid_argument("invalid trace direction");
            direction=true;
        } else if (args[i]=="--budget" && !budget) {
            request.budget=positive(value,100000);
            budget=true;
        } else throw std::invalid_argument("invalid trace option");
    }
    if (root.empty()) throw std::invalid_argument("trace requires --source ROOT");
    trace::Session session(args[1],trace::directory_loader(root));
    session.query(request,std::cout);
}

// Resolve both generations before emitting the first path.
void changed(const std::vector<Text>& args) {
    if (args.size()!=3) throw std::invalid_argument("expected BEFORE AFTER");
    auto files=changed_files(args[1],args[2],cli::cache_limit());
    std::cout << R"({"files":[)";
    for (size_t i=0;i<files.size();++i) {
        if (i) std::cout << ',';
        std::cout << quote(files[i]);
    }
    std::cout << "]}\n";
}

// Read one byte past the limit to distinguish a full buffer from overflow.
// Only stable labels are returned, even if the input contains credentials.
void detect_language(const std::vector<Text>& args) {
    if (args.size()!=1 && !(args.size()==3 && args[1]=="--context"))
        throw std::invalid_argument("expected detect-language [--context API]");
    char bytes[16385];
    std::cin.read(bytes,sizeof bytes);
    if (std::cin.bad()) throw std::runtime_error("fragment input failed");
    auto result=fragments::recognize(Text(bytes,size_t(std::cin.gcount())),args.size()==3?args[2]:Text{});
    std::cout << "{\"language\":" << quote(result.language)
              << ",\"score\":" << result.score << ",\"reason\":" << quote(result.reason) << "}\n";
}

// Dispatch CLI arguments a without argv[0] and write the result to stdout.
// Invalid commands raise std::invalid_argument. Snapshot errors propagate to main.
void execute(const std::vector<Text>& a) {
    if (a.size()==1 && a[0]=="--version") return print_version(std::cout);
    if (!a.empty() && a[0]=="detect-language") return detect_language(a);
    if (a.size()<2) throw std::invalid_argument(std::string(usage));
    auto cmd=a[0];
    cli::Plugins plugins;
    if (cmd=="solc" && (a.size()==3 || a.size()==4)) {
        std::cout << solc::import_ast(a[1],a.size()==4?a[2]:Text{},a.back()) << '\n';
        return;
    }
    if (cmd=="grammar-rules" && a.size()==2) {
        auto file=cli::Plugins::source(a[1]);
        check_utf8(file.text);
        std::cout<<grammar_hints(file).json()<<'\n';
        return;
    }
    if (cmd=="archive-update") {
        const Languages* languages=nullptr;
        std::vector<Text> args{cmd,a[1]};
        for (size_t i=2;i<a.size();++i) {
            if (a[i]=="--plugin" && i+1<a.size()) languages=plugins.load(a[++i]);
            else if (a[i]=="--grammar" && i+1<a.size()) languages=plugins.guide(a[++i]);
            else args.push_back(a[i]);
        }
        return cli::archive_command(args,languages);
    }
    if (cli::keyword(cmd,"VACUUM") || cli::keyword(cmd,"ANALYZE")) return cli::maintenance(a);
    if (cmd=="pack" || cmd=="unpack" || cmd=="archive-verify" ||
        cmd=="archive-space" || cmd=="archive-vacuum" ||
        cmd=="archive-read" || cmd=="archive-compact") return cli::archive_command(a);
    if (cmd=="input-summary" && a.size()==2) {
        if (!fs::exists(a[1])) throw std::invalid_argument("missing snapshot");
        std::cout << InputSummary::load(a[1]).json() << '\n';
        return;
    }
    if (cmd=="changed-files") return changed(a);
    if (cmd=="trace") return trace_values(a);
    // Read commands accept the same snapshot path in either storage form.
    // Pin one generation for every logical file opened by this command.
    bool report=cmd=="redundancy" || cmd=="motifs" || cmd=="proof-slice";
    bool read=cmd=="impact" || cmd=="profile" || cmd=="stats" || cmd=="export" || cmd=="verify" ||
              cmd=="symbol" || cmd=="search" || cmd=="callers" || cmd=="callees" ||
              cmd=="node" || cmd=="stable" || cmd=="tree" || cmd=="path" || report;
    std::optional<ArchiveView> archiveView;
    std::optional<ArchiveSession> access;
    if (read && fs::is_regular_file(fs::symlink_status(a[1]))) {
        archiveView.emplace(a[1],cli::cache_limit());
        if (cmd=="stats" && a.size()==2) {
            std::cout << archive_metadata(*archiveView) << '\n';
            return;
        }
        access.emplace(&*archiveView,a[1]);
        if (cmd=="verify") archiveView->verify();
    }
    if (cmd=="impact") return impact(Snapshot(a[1]),impact_request(a),std::cout);
    if (report) return graph_report(a);
    if (cmd=="profile") {
        double minimum=0;
        fs::path calibration;
        bool filtered=false;
        for (size_t i=2;i<a.size();i+=2) {
            if (i+1>=a.size() || a[i+1].empty()) throw std::invalid_argument("missing profile option value");
            if (a[i]=="--calibration" && calibration.empty()) {
                calibration=a[i+1];
                continue;
            }
            if (a[i]!="--min-confidence" || filtered) throw std::invalid_argument("invalid profile option");
            filtered=true;
            if (!profile::probability(a[i+1],minimum))
                throw std::invalid_argument("invalid confidence threshold");
        }
        return profile::render(a[1],minimum,std::cout,calibration);
    }
    if (cmd=="build" || cmd=="stream" || cmd=="update") {
        size_t start=cmd=="stream" ? 2 : 3;
        if (a.size()<start) throw std::invalid_argument(std::string(usage));
        Options options;
        bool selected=false,archive=false;
        if (cmd=="update") {
            if (a[1].empty()) throw std::invalid_argument("expected previous snapshot");
            options.previous=a[1];
        }
        for (size_t i=start;i<a.size();++i) {
            if (a[i]=="--index") options.index=true;
            else if (a[i]=="--skip-nontext" && cmd=="build") {
                options.onNonText=[](Text path,Text reason) {
                    std::cerr << R"({"skipped":)" << quote(path) << R"(,"reason":)" << quote(reason) << "}\n";
                };
            }
            else if (a[i]=="--plugin" && i+1<a.size()) options.languages=plugins.load(a[++i]);
            else if (a[i]=="--grammar" && i+1<a.size()) options.languages=plugins.guide(a[++i]);
            else if (a[i]=="--jobs" && cmd!="update" && i+1<a.size())
                options.workers=unsigned(positive(a[++i]));
            else if (a[i]=="--segmented" && cmd!="update") options.segmented=true;
            else if (a[i]=="--docs" && cmd!="update") options.documentation=true;
            else if (a[i]=="--incremental" && cmd!="update") options.incremental=true;
            else if (a[i]=="--archive" && cmd!="update") archive=true;
            else if (a[i]=="--probabilistic" && cmd!="update") options.probabilistic=true;
            else if (a[i]=="--infer" && cmd!="update") options.infer=true;
            else if (cmd!="update" && (a[i]=="--structure" || a[i].starts_with("--structure="))) {
                options.structure=structure_flags(a[i],selected);
                if (options.structure) options.semantic=true;
            }
            else if (a[i]=="--semantic" && cmd!="update") options.semantic=true;
            else if (a[i]=="--define" && i+1<a.size()) options.defines.emplace_back(a[++i]);
            else throw std::invalid_argument("expected --skip-nontext (build only), --plugin LIB, --jobs N, --segmented, --index, --docs, --incremental, --semantic, --structure, --infer, --archive, --probabilistic or --define SYMBOL");
        }
        fs::path folder=a[start-1];
        auto inputs=cmd=="update" ? InputSummary::load(options.previous) : InputSummary{};
        options.inputs=&inputs;
        if (archive) {
            if (fs::exists(folder) || fs::is_symlink(folder)) throw std::invalid_argument("archive already exists");
            ArchiveSession stage(nullptr,folder);
            options.index=true;
            if (cmd=="build") directory(a[1],stage.next(),options);
            else stream(std::cin,stage.next(),options);
            auto published=stage.publish(folder);
            inputs.save(folder,published.generation);
            return cli::report(published);
        }
        auto stats=cmd=="build" ? directory(a[1],folder,options) : stream(std::cin,folder,options);
        inputs.save(folder);
        if (cmd=="update")
            std::cout << R"({"parsed":)" << stats.parsed << R"(,"rebound":)" << stats.bound
                      << R"(,"reused":)" << stats.reused << R"(,"deleted":)" << stats.deleted
                      << R"(,"decodedFiles":)" << stats.decodedFiles << R"(,"summaryFiles":)" << stats.summaryFiles
                      << R"(,"bindingLookups":)" << stats.bindingLookups
                      << R"(,"consumerLookups":)" << stats.consumerLookups
                      << R"(,"consumerCandidates":)" << stats.consumerCandidates
                      << R"(,"selective":)" << (stats.selective?"true":"false")
                      << R"(,"patched":)" << (stats.patched?"true":"false")
                      << R"(,"callBlocks":)" << stats.callBlocks
                      << R"(,"nodeBlocks":)" << stats.nodeBlocks
                      << R"(,"reverseBlocks":)" << stats.reverseBlocks
                      << R"(,"locationBlocks":)" << stats.locationBlocks
                      << R"(,"reusedMethods":)" << stats.reusedMethods
                      << R"(,"reusedRecords":)" << stats.reusedRecords
                      << R"(,"fastUpdate":)" << (stats.fastUpdate?"true":"false")
                      << R"(,"graphIO":)" << io(stats.graph) << R"(,"indexIO":)" << io(stats.index)
                      << R"(,"symbolIO":)" << io(stats.symbols)
                      << R"(,"bindingIO":)" << io(stats.bindings)
                      << (stats.profile.size ? R"(,"profileIO":)"+io(stats.profile) : std::string{})
                      << R"(,"snapshot":)" << Snapshot(folder).metadata() << "}\n";
        else query(Snapshot(folder),"stats","","",0,std::cout);
        return;
    }
    if (!read) throw std::invalid_argument("unknown command");
    Text key;
    size_t limit=20;
    if (cmd=="stats" || cmd=="export" || cmd=="verify") {
        if (a.size()!=2) throw std::invalid_argument("expected a snapshot");
    } else if (cmd=="search") {
        return search_request(a);
    } else if (cmd=="path") {
        QueryPage page;
        auto request=path_request(a,page);
        Snapshot graph(a[1]);
        auto start=graph.find(a[2]),goal=graph.find(a[3]);
        if (page.enabled()) return path_page(graph,start,goal,request,page,std::cout);
        auto result=shortest_path(graph,start,goal,request);
        write_path(graph,result,std::cout);
        std::cout << '\n';
        return;
    } else {
        if (a.size()!=3 && !(a.size()==5 && a[3]=="--limit" && cmd!="node" && cmd!="stable"))
            throw std::invalid_argument("expected KEY [--limit N]");
        key=a[2];
        if (a.size()==5) limit=positive(a[4]);
    }
    Snapshot graph(a[1]);
    if (cmd=="verify" && graph.metadata().find(R"("probabilistic":true)")!=Text::npos)
        profile::verify(a[1],graph);
    if (cmd=="stable") {
        std::cout << R"({"stableId":)" << quote(stable_id(graph,graph.find(key))) << "}\n";
    } else if (cmd=="symbol") {
        auto ids=SymbolIndex(a[1],graph).exact(graph,key,limit+1);
        symbol_rows(graph,ids,limit,std::cout);
    } else query(graph,cmd,key,"",limit,std::cout);
}
}

// Only the CLI sets the process locale. The library inherits the caller's locale.
int main(int argc,char** argv) {
    std::ios::sync_with_stdio(false);
    if (!std::setlocale(LC_CTYPE,"C.UTF-8")) std::setlocale(LC_CTYPE,"en_US.UTF-8");
    try {
        // Keep machine-readable stdout stable. The opt-in report measures
        // scratch payload, excluding final artifacts and filesystem metadata.
        const auto* diagnostics=std::getenv("CT_SCRATCH_STATS");
        if (diagnostics && ct::Text(diagnostics)=="1") {
            ct::storage::scratch_observer=[](const char* name,size_t size,size_t written,size_t read) noexcept {
                std::fprintf(stderr,"{\"scratch\":\"%s\",\"bytes\":%zu,\"written\":%zu,\"read\":%zu}\n",
                             name,size,written,read);
            };
        }
        if (argc==2 && ct::Text(argv[1])=="--help") std::cout << usage;
        else execute(std::vector<ct::Text>(argv+1,argv+argc));
        std::cout.flush();
        return std::cout ? 0 : 1;
    } catch (const ct::ReplayRequired& e) {
        std::cerr << "code-tree: " << e.what() << '\n';
        return argc>1 && ct::Text(argv[1])=="update" ? 75 : 1;
    } catch (const std::exception& e) {
        std::cerr << "code-tree: " << e.what() << '\n';
        return 1;
    }
}
