#include "languages/registry.hpp"
#include "source_encoding.hpp"
#include "stream.hpp"
#include "design.hpp"
#include "facts.hpp"
#include "projects.hpp"
#include <charconv>
#include <algorithm>
#include <fstream>
#include <sstream>
#include <set>
#include <iomanip>

namespace ct {
// Reject invalid, overlong, surrogate and out-of-range sequences before tokenization.
void check_utf8(Text s) {
    while (!s.empty()) {
        unsigned char b=s.front();
        s.remove_prefix(1);
        if (b<128) continue;
        if (b<194 || b>244) throw std::invalid_argument("invalid UTF-8 lead byte");
        int n=1+(b>=224)+(b>=240);
        unsigned code=b & (63u>>n);
        for (int i=0;i<n;++i) {
            if (s.empty() || (s.front()&192)!=128) throw std::invalid_argument("invalid UTF-8 sequence");
            code=(code<<6)|(s.front()&63);
            s.remove_prefix(1);
        }
        if ((n==2 && code<2048) || (n==3 && code<65536) || code>0x10ffff ||
            (code>=0xd800 && code<=0xdfff)) throw std::invalid_argument("invalid UTF-8 scalar");
    }
}

// Return a provider key without looking at any source text.
std::string provider(Text path) {
    if (path.ends_with(".cs")) return "native-csharp";
    if (path.ends_with(".py")) return "native-python";
    auto language=extra_provider(path);
    return language.empty()?project_provider(path):language;
}
namespace {
constexpr size_t max_body=encoding::max_bytes;

// Keep framing bounded even if a client never sends a newline.
std::string line(std::istream& input) {
    std::string text;
    char ch;
    while (input.get(ch) && text.size()<96) {
        if (ch=='\n') return text;
        text+=ch;
    }
    throw std::invalid_argument("short or oversized stream header");
}

// Reject signs, trailing junk and lengths beyond the configured record size.
size_t length(Text token,size_t limit) {
    size_t n=0;
    auto end=token.data()+token.size();
    auto result=std::from_chars(token.data(),end,n);
    if (result.ec!=std::errc{} || result.ptr!=end || n>limit)
        throw std::invalid_argument("invalid stream length");
    return n;
}

// Length framing permits arbitrary UTF-8 text including newlines and END markers.
bool frame(std::istream& input,Change& change) {
    auto header=line(input);
    if (header=="END") {
        if (input.peek()!=EOF || input.bad()) throw std::runtime_error("trailing input");
        return false;
    }
    change.remove=header.starts_with("DEL ");
    if (!change.remove && !header.starts_with("PUT ")) throw std::invalid_argument("expected PUT, DEL or END");
    Text sizes=Text(header).substr(4);
    auto space=sizes.find(' ');
    if (space==Text::npos) throw std::invalid_argument("expected two lengths");
    auto path=length(sizes.substr(0,space),4096);
    auto body=length(sizes.substr(space+1),max_body);
    if (!path || (change.remove && body)) throw std::invalid_argument("invalid path or deletion");
    change.file.path.resize(path);
    change.file.text.resize(body);
    if (!input.read(change.file.path.data(),path) || !input.read(change.file.text.data(),body))
        throw std::runtime_error("incomplete stream frame");
    return true;
}
}

Activity stream(std::istream& input,const fs::path& folder,const Options& options) {
    if (line(input)!="CTSTREAM1") throw std::invalid_argument("expected CTSTREAM1");
    return ingest([&](Change& item){return frame(input,item);},folder,options);
}

// Skip dependencies and links. Template probes keep non-shell .in files out.
bool source_entry(fs::recursive_directory_iterator& it,bool semantic,bool infer,const Languages* languages) {
    static const std::set<std::string> skip={"node_modules","bin","obj","__pycache__","venv","out"};
    const auto& entry=*it;
    if (entry.is_symlink()) return false;
    auto name=entry.path().filename().string();
    if (entry.is_directory()) {
        if (name.starts_with('.') || skip.contains(name)) it.disable_recursion_pending();
        return false;
    }
    if (!entry.is_regular_file()) return false;
    if (name=="NOTES.txt") return it.depth()>0 && entry.path().parent_path().filename()=="templates";
    if (provider(name).empty()) {
        // Only probe regular, non-hidden inputs within the normal source budget.
        if ((!infer && !registered(languages,name)) || name.starts_with('.') || entry.file_size()>max_body) return false;
        for (Text suffix:{".ctg",".cti",".pem",".key",".env",".p12",".pfx"})
            if (name.ends_with(suffix)) return false;
        return true;
    }
    if (!semantic && !project_provider(name).empty() && extra_provider(name).empty()) return false;
    if (!design_provider(name).empty() && entry.file_size()>max_body) return false;
    if (!name.ends_with(".in")) return true;
    std::ifstream probe(entry.path(),std::ios::binary);
    if (!probe) throw std::runtime_error("template read failed");
    char prefix[256];
    probe.read(prefix,sizeof(prefix));
    Text sample(prefix,size_t(probe.gcount()));
    if (!encoding::wide(sample)) return shell_template(name,sample);
    std::string decoded(sample);
    try { encoding::decode(decoded,!probe.eof()); }
    catch (const std::invalid_argument&) { return false; }
    return shell_template(name,decoded);
}

// A mixed checkout may contain arbitrary binary assets. Explicit stream
// frames still undergo the strict validation used for all other input files.
bool text_candidate(const File& file) {
    if (!provider(file.path).empty()) return true;
    if (encoding::wide(file.text)) {
        try { return encoding::candidate(file.text); }
        catch (const std::invalid_argument&) { return false; }
    }
    for (unsigned char ch:file.text)
        if (ch<32 && ch!='\t' && ch!='\n' && ch!='\r' && ch!='\f') return false;
    try { check_utf8(file.text); }
    catch (const std::invalid_argument&) { return false; }
    return true;
}

// Only consume entries discovered under the same stable root.
File read_source(const fs::path& root,const std::string& path) {
    auto full=root/path;
    auto size=fs::file_size(full);
    if (size>max_body) throw std::length_error("source exceeds 16 MiB");
    File file{path,std::string(size,'\0')};
    std::ifstream in(full,std::ios::binary);
    if (!in.read(file.text.data(),size) || in.peek()!=EOF || in.bad())
        throw std::runtime_error("source read failed: "+path);
    return file;
}

// Semantic builds enumerate project inputs first. Both walks stay lazy and
// never follow an include, execute a build script or materialize a file list.
Activity directory(const fs::path& root,const fs::path& folder,const Options& options) {
    if (!options.previous.empty()) throw std::invalid_argument("explicit PUT/DEL stream required for update");
    if (fs::is_symlink(root)) throw std::invalid_argument("symlink root");
    fs::recursive_directory_iterator it(root),end;
    bool settings=options.semantic;
    auto next=[&](Change& change) {
        for (;;) {
            if (it==end) {
                if (!settings) return false;
                settings=false;
                it=fs::recursive_directory_iterator(root);
                continue;
            }
            auto entry=*it;
            // Always visit directories so source_entry can prune ignored subtrees.
            if (options.semantic && !entry.is_symlink() && entry.is_regular_file()) {
                bool project=!project_provider(entry.path().filename().string()).empty();
                if (settings!=project) { ++it; continue; }
            }
            bool take=source_entry(it,options.semantic,options.infer || options.probabilistic,options.languages);
            ++it;
            if (!take) continue;
            change.file=read_source(root,entry.path().lexically_relative(root).generic_string());
            if ((options.infer || options.probabilistic) && !text_candidate(change.file)) continue;
            return true;
        }
    };
    return ingest(next,folder,options);
}

void build(const fs::path& root,const fs::path& folder,const std::vector<std::string>& defines) {
    directory(root,folder,Options{defines,{},false});
}
}
