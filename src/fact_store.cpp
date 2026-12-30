#include "fact_store.hpp"
#include "storage/page_writer.hpp"
#include "storage/page_reader.hpp"
#include "storage/validation.hpp"
#include "../include/code_tree.h"
#include "storage/index_mode.hpp"

namespace ct::storage {
// Non-cryptographic fingerprints are local change indicators, not trust proofs.
uint64_t hash(Text value,uint64_t state) {
    return (hash_bytes(value,state)^value.size())*1099511628211ULL;
}

void put64(Writer& out,uint64_t n) { out.number(Id(n)); out.number(Id(n>>32)); }
uint64_t get64(Reader& in) {
    uint64_t low=in.number();
    return low|(uint64_t(in.number())<<32);
}

// Store only identifiers, coordinates and provider-specific semantic fields.
std::string pack(const Facts& f) {
    Writer out;
    out.number(f.errors);
    out.number(Id(f.nodes.size()));
    // Native providers derive from path and kind. Record sparse runs only
    // for user nodes so unextended records retain their original encoding.
    Writer custom;
    Id runEnd=0;
    for (Id i=0;i<f.nodes.size();++i) {
        const auto& n=f.nodes[i];
        if (i>=runEnd && n.provider.starts_with("user-")) {
            runEnd=i+1;
            while (runEnd<f.nodes.size() && f.nodes[runEnd].provider==n.provider) ++runEnd;
            custom.number(i);
            custom.number(runEnd);
            custom.text(n.provider);
        }
        out.number(n.line);
        out.number(n.column);
        out.text(n.name);
        out.text(n.kind);
        out.text(n.signature);
    }
    out.text(f.declarations);
    out.text(f.references);
    if (!f.objects.empty() || !f.modules.empty() || !f.hardware.empty() || !custom.data.empty()) {
        out.text(f.objects);
        out.text(f.modules);
        if (!f.hardware.empty() || !custom.data.empty()) out.text(f.hardware);
        out.data+=custom.data;
    }
    return std::move(out.data);
}

Facts unpack(const std::string& path,Text data) {
    Reader in{data};
    Facts facts;
    auto language=provider(path);
    if (language.empty()) language="native-inferred";
    facts.errors=in.number();
    auto count=in.number();
    for (Id i=0;i<count;++i) {
        Node n{path,in.number(),in.number(),std::string(in.text()),std::string(in.text()),
               std::string(in.text()),language};
        // A .m or .h provider cannot be recovered from the suffix alone.
        if (n.kind.starts_with("objc-")) {
            language="native-objc";
            n.provider=language;
        }
        // A V declaration precedes its semantic module. Verilog declarations
        // always use hdl-* kinds, even inside functions.
        if (path.ends_with(".v") && n.kind=="function") {
            language="native-inferred";
            n.provider=language;
        }
        if (n.kind=="project") n.provider=project_provider(path);
        if (n.kind.starts_with("structure:")) n.provider="native-structure";
        if (n.kind.starts_with("syntax:")) n.provider="tree-sitter";
        facts.nodes.push_back(std::move(n));
    }
    facts.declarations=in.text();
    facts.references=in.text();
    if (!in.empty()) {
        facts.objects=in.text();
        facts.modules=in.text();
        if (!in.empty()) facts.hardware=in.text();
        Id previous=0;
        while (!in.empty()) {
            auto start=in.number(),end=in.number();
            auto name=in.text();
            if (start<previous || start>=end || end>count || !name.starts_with("user-") || name.size()>69)
                throw std::runtime_error("invalid language provider range");
            for (auto i=start;i<end;++i) facts.nodes[i].provider=name;
            previous=end;
        }
    }
    in.end();
    return facts;
}

// Existing postings are merged by old file ordinal. New records always need keys.
// Only absolute records need them again after an ordinal shift.
void release_keys(Unit& unit,Spool& spool) {
    if (unit.keys.size) return;
    if (!unit.stored_length || (!spool.relative && unit.old!=unit.base)) {
        Writer out;
        strings(out,unit.provides);
        strings(out,unit.needs);
        unit.keys=spool.store(out.data);
    }
    std::vector<std::string>().swap(unit.provides);
    std::vector<std::string>().swap(unit.needs);
}

// Binding requires declarations, module context and the prefix of typed facts.
// Nodes already exist in the graph. Reference payloads stay in their own blocks.
std::string summary(const Facts& f) {
    Writer out;
    out.text(f.declarations);
    out.text(f.modules);
    if (!f.objects.empty()) out.text(Reader{f.objects}.text());
    return pack_summary(f,out.data);
}

// Serialize the compile symbol set and tie the fact cache to the specific graph.
void strings(Writer& out,const std::vector<std::string>& keys) {
    out.number(Id(keys.size()));
    for (auto& key:keys) out.text(key);
}
std::vector<std::string> read_keys(Reader& in) {
    std::vector<std::string> keys;
    Id size=in.number();
    for (Id i=0;i<size;++i) keys.emplace_back(in.text());
    return keys;
}

uint64_t graph_hash(const fs::path& folder) { return graph_digest(GraphFile(folder/"graph.ctg").range()); }

// Relative records use a sentinel. The directory supplies their actual base.
void write_identity(Writer& row,Text path,const Unit& unit,bool semantic,bool relative) {
    row.text(path);
    put64(row,unit.fingerprint);
    put64(row,unit.exports);
    if (semantic) put64(row,unit.config);
    row.number(relative ? unknown : unit.base);
    row.number(unit.count);
    row.number(unit.errors);
}

// Encode fresh facts or a record whose absolute base has changed.
std::string encode_file(Text path,const Unit& unit,Spool& spool,bool semantic,Writer& row) {
    row.data.clear();
    write_identity(row,path,unit,semantic,spool.relative);
    if (!unit.keys.size) throw std::logic_error("missing file dependency facts");
    spool.append(unit.keys,row.data);
    if (unit.slice.size>=unknown) throw std::length_error("fact too large");
    row.number(Id(unit.slice.size));
    spool.append(unit.slice,row.data);
    return codec::pack_record(row.data);
}


// Incremental snapshots use a directory of independent root-checked
// groups. Plain --index uses one serial checksum over the header and records.
WriteStats save_cache(const fs::path& folder,const Options& options,const Files& files,Spool& spool) {
    auto& base=options.previous;
    BlockWriter output(folder/"facts.cti",base.empty()?base:base/"facts.cti");
    Writer header;
    index_mode::write(header,options,spool);
    put64(header,graph_hash(folder));
    strings(header,options.defines);
    uint64_t check=hash(header.data);
    output.write(header.data.data(),header.data.size());
    if (options.incremental) {
        catalog::PageWriter pages{output,spool,options.semantic,0,0,{}};
        spool.factCheck=pages.write(files,check);
        output.write(reinterpret_cast<const char*>(&spool.factCheck),sizeof(spool.factCheck));
        return output.finish();
    }
    const auto& prior=spool.cache;
    FactGroups groups;
    Writer row;
    // Preserve the original frame boundaries for hashing, but pass adjacent
    // length-prefixed records to the writer as one borrowed span. Padding is
    // always regenerated because earlier insertions can move group boundaries.
    size_t begin=0,end=0;
    auto flush=[&] {
        if (begin<end) output.write(prior->view().data()+begin,end-begin);
        begin=end=0;
    };
    for (auto& [path,unit]:files) {
        size_t length=unit.stored_length;
        if (prior && length && unit.old==unit.base) {
            size_t start=unit.stored_offset-sizeof(Id);
            if (start!=end) {
                flush();
                begin=start;
            }
            check=hash(prior->view().substr(unit.stored_offset,length),check);
            end=unit.stored_offset+length;
        } else {
            flush();
            auto record=encode_file(path,unit,spool,options.semantic,row);
            length=record.size();
            if (length>=unknown) throw std::length_error("cache entry too large");
            Id size=Id(length);
            check=hash(record,check);
            output.write(reinterpret_cast<const char*>(&size),sizeof(size));
            output.write(record.data(),length);
        }
        if (auto padding=groups.advance(length)) {
            flush();
            static constexpr char zeros[FactGroups::alignment]={};
            output.write(zeros,padding);
        }
    }
    flush();
    spool.factCheck=check;
    output.write(reinterpret_cast<const char*>(&check),sizeof(check));
    return output.finish();
}

// Invalid or mismatched caches are rejected before consuming the change stream.
void load_cache(Options& options,Spool& spool,CacheUse use) {
    spool.cache=std::make_unique<Mapping>(options.previous/"facts.cti");
    spool.graph=std::make_unique<Snapshot>(options.previous);
    Text body=spool.cache->view();
    if (body.size()<8) throw std::runtime_error("short fact cache");
    Reader data{body.substr(0,body.size()-8)},footer{body.substr(body.size()-8)};
    index_mode::read(data,options,spool,use);
    // Old semantic Python indexes do not contain module call sites. A delta
    // cannot recover those source bytes from the cached declarations.
    auto metadata=spool.graph->metadata();
    if (use==CacheUse::update && options.semantic && metadata.find(R"("native-python":{)")!=Text::npos &&
        metadata.find(python_module_calls_fact)==Text::npos)
        throw std::invalid_argument("Python module call facts changed, rebuild the index");
    auto expectedGraph=get64(data);
    GraphCheck graphCheck(spool.graph->range());
    options.defines=read_keys(data);
    auto check=hash(body.substr(0,body.size()-8-data.data.size()));
    // Validate all frame boundaries and the checksum before decompressing anything.
    spool.records=data.data;
    if (options.incremental) {
        check=catalog::read(spool,check);
        spool.frames=spool.records;
    } else {
        FactGroups validation;
        while (!data.empty()) {
            auto record=data.text();
            ++spool.cached_files;
            check=hash(record,check);
            if (data.take(validation.advance(record.size())).find_first_not_of(char(0))!=Text::npos)
                throw std::runtime_error("invalid fact padding");
        }
    }
    if (check!=get64(footer)) throw std::runtime_error("damaged fact cache");
    PageCheck pageCheck(spool);
    if (options.incremental) {
        spool.symbols=std::make_unique<SymbolIndex>(options.previous,*spool.graph);
        if (options.documentation) spool.docs=std::make_unique<Mapping>(options.previous/"docs.ndjson",true);
        spool.directory=spool.symbols->directory(check,spool.docs?hash(spool.docs->view()):0);
        if (spool.preceding(spool.pages.size()).directoryEnd!=spool.directory.size())
            throw std::runtime_error("invalid file directory size");
        spool.bindings=std::make_unique<Mapping>(options.previous/"bindings.ctb");
        validate_bindings(spool,check);
        spool.stable=spool.sameFacts=true;
    }
    pageCheck.finish();
    if (graphCheck.value()!=expectedGraph) throw std::runtime_error("index and snapshot mismatch");
}

// Decode an individual facts block. Structural edits use this same reader
// for a conservative dependency rebuild, including formerly unresolved keys.
std::string hydrate(const std::string& path,Unit& unit,Spool& spool,bool semantic) {
    auto encoded=spool.cache->view().substr(unit.stored_offset,unit.stored_length);
    auto decoded=codec::unpack_record(encoded);
    ++spool.decoded;
    Reader row{decoded};
    if (row.text()!=path || get64(row)!=unit.fingerprint || get64(row)!=unit.exports ||
        (semantic && get64(row)!=unit.config) || row.number()!=(spool.relative ? unknown : unit.old) ||
        row.number()!=unit.count ||
        row.number()!=unit.errors) throw std::runtime_error("mismatched fact directory");
    unit.provides=read_keys(row);
    unit.needs=read_keys(row);
    std::string packed(row.text());
    row.end();
    unit.slice=spool.store(packed);
    unit.lazy=false;
    return packed;
}

// The standalone facts record stores the original ordinal explicitly.
void read_identity(Reader& row,Unit& unit,bool semantic) {
    unit.fingerprint=get64(row);
    unit.exports=get64(row);
    if (semantic) unit.config=get64(row);
    unit.old=unit.base=row.number();
    unit.count=row.number();
    unit.errors=row.number();
    unit.dirty=false;
}

// Recover resolver inputs without decoding callers or rebuilding dependency sets.
Facts declarations_only(const std::string& path,const Unit& unit,const Snapshot& graph,
                        const std::vector<bool>& methods) {
    Facts f;
    f.errors=unit.errors;
    auto raw=unpack_summary(unit.priorSummary,graph,unit.old,unit.count,methods);
    Reader row{raw};
    f.declarations=row.text();
    f.modules=row.text();
    f.objects=row.data;
    for (Id i=0;i<unit.count;++i) {
        auto n=graph.node(unit.old+i);
        f.nodes.push_back({path,n.line,n.column,std::string(graph.text(n.name)),
            std::string(graph.text(n.kind)),std::string(graph.text(n.signature)),std::string(graph.text(n.provider))});
    }
    return f;
}

// Restore only the projects needed before asking the configuration selector.
static void restore_project(const std::string& path,const Unit& unit,Spool& spool) {
    ++spool.projectSummaries;
    spool.context.restore(path,declarations_only(path,unit,*spool.graph).modules);
}


// An unchanged first PUT needs only the path and source fingerprint.
// Project context is still required before parsing any changed source.
bool open_page(const Options& options,Files& files,Spool& spool,Text path) {
    if (options.documentation || !spool.graph->can_replace_metadata() || spool.pages.empty())
        return false;
    return select_group(options,files,spool,path);
}

// Restore only groups which the directory marks as containing project files.
void restore_settings(Spool& spool) {
    for (size_t i=0;i<spool.pages.size();++i) {
        if (!spool.pages[i].projects) continue;
        visit_page(spool,i,true,[&](const std::string& name,const Unit& unit){
            if (!project_provider(name).empty()) restore_project(name,unit,spool);
        });
    }
}

// Reconstitute the full view before another change or any resolver runs.
// Already scanned sources cannot be pulled from the stream a second time.
void expand_pages(const Options& options,Files& files,Spool& spool) {
    if (!spool.partial()) return inflate(options,files,spool);
    Files selected;
    selected.swap(files);
    inflate(options,files,spool);
    for (auto& [name,unit]:selected)
        if (unit.dirty) files.at(name)=std::move(unit);
    spool.selected=SIZE_MAX;
}

// Only the fixed-width manifest can change when packed facts are identical.
std::string page_metadata(const Files& files,Spool& spool,bool semantic) {
    std::string json(spool.graph->metadata());
    constexpr Text marker=R"("manifestFnv64":")";
    auto pos=json.find(marker);
    if (pos==Text::npos || json.size()-pos-marker.size()<16)
        throw std::runtime_error("missing manifest");
    char digits[16];
    auto end=std::to_chars(digits,digits+16,manifest(files,spool,semantic),16).ptr;
    auto start=pos+marker.size();
    auto output=json.begin()+start;
    std::fill_n(output,16-(end-digits),'0');
    std::copy_backward(digits,end,output+16);
    return json;
}

// The per-file summary and compressed frame are strictly in the same path
// order. No offsets supplied by a client are used as unchecked pointers.
void inflate(const Options& options,Files& files,Spool& spool) {
    bool needProjects=options.semantic && spool.projectSummaries==0;
    Reader records{spool.records},directory{spool.directory},docs{spool.docs?spool.docs->view():Text{}};
    spool.records={};
    auto body=spool.cache->view();
    FactGroups groups;
    size_t base=0;
    Text previous;
    while (!records.empty()) {
        auto record=records.text();
        records.take(groups.advance(record.size()));
        Unit unit;
        unit.stored_offset=size_t(record.data()-body.data());
        unit.stored_length=record.size();
        std::string path;
        if (spool.symbols) {
            path=SymbolIndex::path(directory,previous);
            read_summary(unit,directory,docs,base,options.semantic,spool.relative);
            unit.directoryEnd=spool.directory.size()-directory.data.size();
            if (needProjects && !project_provider(path).empty())
                restore_project(path,unit,spool);
        } else {
            auto decoded=codec::unpack_record(record);
            ++spool.decoded;
            Reader row{decoded};
            path=row.text();
            read_identity(row,unit,options.semantic);
            unit.provides=read_keys(row);
            unit.needs=read_keys(row);
            if (path.ends_with(".m") || path.ends_with(".h") || path.ends_with(".mm"))
                unit.objc=std::binary_search(unit.provides.begin(),unit.provides.end(),"objc:unit:"+path);
            if (path.ends_with(".v"))
                unit.inferredV=std::binary_search(unit.provides.begin(),unit.provides.end(),"infer:v:"+path);
            auto packed=row.text();
            unit.slice=spool.store(packed);
            if (options.semantic && !project_provider(path).empty())
                spool.context.restore(path,unpack(path,packed).modules);
            row.end();
        }
        if (base!=unit.old || base+unit.count>spool.graph->size()) throw std::runtime_error("bad file ordinal");
        base+=unit.count;
        // Both writers serialize the same ordered map. Reject duplicate or
        // reordered names before relying on this order for bulk row reuse.
        if (!files.empty() && path<=previous) throw std::runtime_error("unordered cache entry");
        if (spool.symbols) {
            if (files.size()>=unknown) throw std::length_error("too many cached files");
            unit.priorFile=Id(files.size());
        }
        auto entry=files.emplace_hint(files.end(),std::move(path),std::move(unit));
        previous=entry->first;
    }
    directory.end();
    docs.end();
    if (base!=spool.graph->size()) throw std::runtime_error("incomplete file directory");
}

// Copy existing NDJSON slices in path order. Omitted and deleted comments
// never leave placeholders, even if the last live comment disappears.
void write_docs(const fs::path& folder,const Options& options,const Files& files,Spool& spool) {
    auto base=options.previous;
    BlockWriter docs(folder/"docs.ndjson",base.empty()?base:base/"docs.ndjson");
    for (auto& [path,unit]:files) {
        if (unit.comments.size) {
            auto bytes=spool.load(unit.comments);
            docs.write(bytes.data(),bytes.size());
        } else docs.write(unit.priorComments.data(),unit.priorComments.size());
    }
    docs.finish();
}

// Directory entries carry no code or comments. Tie the ordered slices to
// the exact graph, compressed frames and optional documentation companion.
WriteStats save_symbols(const fs::path& folder,const Options& options,const Files& files,Spool& spool) {
    Snapshot graph(folder);
    auto docs=options.documentation?hash(Mapping(folder/"docs.ndjson",true).view()):0;
    SymbolWriter out(folder,options.previous,graph,spool.factCheck,docs,
                     spool.stable?spool.symbols.get():nullptr,
                     spool.stable?nullptr:spool.symbols.get(),&files);
    Writer row;
    // The directory uses relative lengths, independent of the name permutation.
    // Reuse unchanged runs even when the new graph shifts node ordinals.
    const bool retainedPaths=catalog::same_paths(files,spool);
    size_t begin=0,end=0;
    Text last;
    if (spool.partial()) {
        auto prior=spool.preceding(spool.selected);
        end=prior.directoryEnd;
        last=prior.last;
    }
    for (auto& [path,unit]:files) {
        if (retainedPaths) {
            if (unit.directoryEnd<=end || unit.directoryEnd>spool.directory.size())
                throw std::logic_error("invalid directory boundary");
            if (!unit.summary.size) {
                last=path;
                end=unit.directoryEnd;
                continue;
            }
            if (begin<end) out.reuse(spool.directory.substr(begin,end-begin),last);
            begin=end=unit.directoryEnd;
        }
        row.data.clear();
        row.text(path);
        put64(row,unit.fingerprint);
        put64(row,unit.exports);
        append_count(row.data,Id(unit.objc) | (unit.config ? 2u : 0u) | (unit.inferredV ? 4u : 0u));
        if (unit.config) put64(row,unit.config);
        append_count(row.data,unit.count);
        append_count(row.data,unit.errors);
        size_t bytes=unit.summary.size ? unit.summary.size : unit.priorSummary.size();
        if (bytes>=unknown) throw std::length_error("oversized summary");
        append_count(row.data,Id(bytes));
        if (unit.summary.size) spool.append(unit.summary,row.data);
        else row.data.append(unit.priorSummary);
        if (spool.relative) {
            append_count(row.data,Id(unit.tagBytes()));
            if (unit.tags.size) spool.append(unit.tags,row.data);
            else row.data.append(unit.priorTags);
        }
        append_count(row.data,Id(unit.comments.size+unit.priorComments.size()));
        out.entry(row.data);
    }
    if (spool.partial()) {
        end=spool.directory.size();
        last=spool.pages.back().last;
    }
    if (begin<end) out.reuse(spool.directory.substr(begin,end-begin),last);
    if (retainedPaths && end!=spool.directory.size()) throw std::logic_error("incomplete directory reuse");
    return out.finish();
}
}
