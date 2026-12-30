#include "languages/registry.hpp"
#include "source_encoding.hpp"
#include "input_summary.hpp"
#include "v_source.hpp"
#include "pipeline/scan_pool.hpp"
#include "pipeline/header_recovery.hpp"
#include "profile_store.hpp"
#include "native_tokens.hpp"
#include "documentation.hpp"
#include "storage/consumers.hpp"
#include "resolution/dependencies.hpp"
#include "resolution/csharp_delta.hpp"
#include "resolution/typed_delta.hpp"
#include <optional>
#include <unordered_set>

namespace ct::pipeline {
using namespace storage;
namespace {
using Keys=std::unordered_set<std::string>;

void normalize(std::vector<std::string>& values) {
    std::sort(values.begin(),values.end());
    values.erase(std::unique(values.begin(),values.end()),values.end());
}

// Reject paths that cannot identify a unique project-relative module.
void validate_path(const std::string& path,bool infer) {
    check_utf8(path);
    if (path.empty() || path.size()>4096 || path.front()=='/' || path.find('\0')!=Text::npos ||
        path.find('\\')!=Text::npos || path.find("//")!=Text::npos || (!infer && provider(path).empty()))
        throw std::invalid_argument("invalid or unsupported source path");
    // Paths are slash-separated UTF-8 already. Scan borrowed components
    // without constructing a filesystem path or allocating a component list.
    Text remaining=path;
    while (!remaining.empty()) {
        auto slash=remaining.find('/');
        auto part=remaining.substr(0,slash);
        if (part==".." || part==".") throw std::invalid_argument("non-canonical path");
        if (slash==Text::npos) break;
        remaining.remove_prefix(slash+1);
    }
}

// Keep malformed encodings distinct from invalid paths, unsupported types and limits.
void decode_source(File& file,bool infer) {
    auto& path=file.path;
    auto& text=file.text;
    if (text.size()>encoding::max_bytes) throw std::length_error("source exceeds 16 MiB");
    if (provider(path)=="native-blender") return; // Binary records are validated by the Blender reader.
    encoding::decode(text);
    // Lone carriage returns delimit physical source lines too. Preserve byte
    // offsets, CRLF pairs and binary assets for stable incremental coordinates.
    // The shared brace lexer handles CR natively. Its incremental syntax
    // adapter must see the original separators to decline unsafe token reuse.
    auto route=provider(path);
    bool original=route=="native-java" || route=="native-go" || route=="native-c" ||
                  route=="native-cpp" || route=="native-javascript" || route=="native-typescript";
    if (!original) {
        for (size_t i=text.find('\r');i!=Text::npos;i=text.find('\r',i+1))
            if (i+1==text.size() || text[i+1]!='\n') text[i]='\n';
    }
    if (infer && provider(path).empty()) {
        if (!text_candidate(file)) throw std::invalid_argument("expected UTF-8 text for inference");
    } else {
        if (text.find('\0')!=Text::npos) throw std::invalid_argument("binary source");
        check_utf8(text);
    }
}

uint64_t settings(const Project& project);

// Parsing borrows immutable settings. Project mutation and storage stay on the producer.
Facts analyze_native(File& file,const Options& options,const Project& config) {
    if (options.semantic) {
        Syntax* adapter=options.syntax;
        if (options.tokenCache) adapter=options.tokenCache;
        auto key=adapter?settings(config):0;
        if (options.tokenCache)
            for (const auto& define:options.defines) key=hash(define,key);
        return semantic_scan(file,config,options.defines,adapter,key,options.structure,options.infer && v_source(file));
    }
    if (options.infer && (provider(file.path).empty() || v_source(file))) return scan_inferred(file);
    if (file.path.ends_with(".cs")) return scan_csharp(file,options.defines);
    if (file.path.ends_with(".py")) return scan_python(file);
    return scan_extra(file,options.defines);
}

// A primary parser owns its file even if it emits nothing. Augmentation
// runs after the native passes, with the unmasked text for C-family inputs.
Facts analyze(File& file,const Options& options,const Project& config) {
    auto plugin=registered(options.languages,file.path);
    if (!plugin) return analyze_native(file,options,config);
    if (plugin->primary()) {
        auto facts=plugin->scan(file);
        if (options.semantic && !facts.nodes.empty()) {
            add_module(file,facts,false);
            facts.nodes.back().provider=plugin->provider;
        }
        return facts;
    }
    std::optional<File> original;
    if (options.semantic) {
        auto lang=provider(file.path);
        if (lang=="native-c" || lang=="native-cpp") original=file;
    }
    auto facts=analyze_native(file,options,config);
    if (original) file=std::move(*original);
    options.languages->extend(file,facts,options.semantic);
    return facts;
}

// Track ordinal changes as well as signature changes. Both may affect a cached target.
Unit store_facts(const File& file,const Options& options,Spool& spool,uint64_t fingerprint,Facts& f) {
    if (options.semantic && !project_provider(file.path).empty()) f.modules=spool.context.insert(file);
    Unit unit;
    unit.objc=!f.nodes.empty() && f.nodes.front().kind.starts_with("objc-");
    unit.inferredV=options.infer && v_source(file);
    if (unit.inferredV && !options.incremental) f.provides.push_back("infer:v:"+file.path);
    unit.fingerprint=fingerprint;
    unit.slice=spool.store(pack(f));
    if (options.incremental && spool.relative) capture_calls(unit,spool,file.path,f.references);
    if (options.incremental) unit.summary=spool.store(summary(f));
    auto parser=options.documentation?registered(options.languages,file.path):nullptr;
    if (options.documentation && (!parser || !parser->noDocs) && provider(file.path)!="native-blender") {
        auto comments=documentation(file,f.nodes);
        if (!comments.empty()) unit.comments=spool.store(comments);
    }
    unit.exports=hash(f.declarations);
    if (options.semantic) {
        unit.exports=hash(f.modules,unit.exports);
        if (!f.objects.empty()) unit.exports=hash(Reader{f.objects}.text(),unit.exports);
    }
    for (auto& n:f.nodes) unit.exports=hash(n.signature,hash(n.name,unit.exports));
    unit.count=Id(f.nodes.size());
    unit.errors=f.errors;
    if (options.incremental && options.semantic) resolution::index_dependencies(file.path,f);
    if (options.index || !options.previous.empty()) {
        normalize(f.provides);
        normalize(f.requires_keys);
        unit.provides=std::move(f.provides);
        unit.needs=std::move(f.requires_keys);
        if (spool.relative) consumers::capture(unit,spool);
        if (options.previous.empty()) release_keys(unit,spool);
    }
    return unit;
}

// Invalidate an exporter and reverse dependencies even when a lookup was
// previously ambiguous or unresolved. Propagate through changed type contexts.
void invalidate(Files& files,Keys seeds) {
    if (seeds.empty()) return;
    consumers::expand_hierarchy(seeds);
    // A new export with no former consumers is common. Check for a seed
    // before allocating a global reverse map for transitive propagation.
    bool matched=false;
    for (const auto& [_,unit]:files) {
        for (const auto& key:unit.needs) {
            if (seeds.contains(key) || (key.starts_with("cs:t:") && key.ends_with("[]") &&
                seeds.contains(key.substr(0,key.size()-2)))) { matched=true; break; }
        }
        if (matched) break;
    }
    if (!matched) return;
    std::unordered_map<Text,std::vector<Unit*>> consumers;
    for (auto& [_,unit]:files)
        for (auto& key:unit.needs) {
            consumers[key].push_back(&unit);
            if (key.starts_with("cs:t:") && key.ends_with("[]"))
                consumers[Text(key).substr(0,key.size()-2)].push_back(&unit);
        }
    // References to unordered_set elements survive rehash. Unit keys
    // remain alive until this traversal finishes.
    std::vector<Text> pending(seeds.begin(),seeds.end());
    while (!pending.empty()) {
        auto found=consumers.find(pending.back());
        pending.pop_back();
        if (found==consumers.end()) continue;
        for (auto unit:found->second) {
            unit->dirty=true;
            for (const auto& key:unit->provides) {
                if (!seeds.insert(key).second) continue;
                pending.push_back(key);
                auto alias=consumers::hierarchy_alias(key);
                if (alias.empty()) continue;
                auto [entry,added]=seeds.insert(std::move(alias));
                if (added) pending.push_back(*entry);
            }
        }
    }
}

// A file can be reused only under the same effective settings. Changes to
// project membership alone do not require resubmitting unrelated sources.
uint64_t settings(const Project& project) {
    Writer data;
    strings(data,project.defines);
    strings(data,project.includes);
    data.number(Id(project.aliases.size()));
    for (auto& [name,path]:project.aliases) {
        data.text(name);
        data.text(path);
    }
    return hash(data.data)|1;
}

std::string family(Text path) {
    auto value=provider(path);
    if (value=="native-typescript" || value=="native-javascript") return "es";
    if (value=="native-c" || value=="native-cpp") return "cc";
    return value;
}

// A TypeScript unit with no import or re-export never consults a path alias.
// Leave it reusable when only tsconfig paths changed. False positives here
// merely request a conservative replay of the original file.
bool uses_settings(const File& file) {
    if (file.path.ends_with(".metal") || objective_c(file)) return true;
    auto language=provider(file.path);
    if (language=="native-typescript" || language=="native-javascript")
        return file.text.find("import")!=Text::npos || file.text.find("from")!=Text::npos;
    return language=="native-csharp" || language=="native-c" || language=="native-cpp";
}

}

// Pull exactly one new source at a time. A repeated path inside one transaction is rejected.
void consume(NextChange next,const Options& options,Files& files,Spool& spool,Activity& stats) {
    Keys touched,seeds,changed;
    bool projects_changed=false,csharp_projects_changed=false;
    ScanPool pool(analyze,options);
    HeaderRecovery recovery;
    auto save=[&](ScanLane& lane) {
        auto unit=store_facts(lane.file,options,spool,lane.digest,lane.facts);
        unit.config=lane.key;
        recovery.collect(options,lane.file,lane.facts,unit);
        files.at(lane.file.path)=std::move(unit);
        lane.facts={};
        lane.file={};
        ++stats.parsed;
    };
    for (;;) {
        Change item;
        if (!next(item)) break;
        auto plugin=registered(options.languages,item.file.path);
        auto& path=item.file.path;
        bool infer=options.infer || plugin;
        validate_path(path,infer);
        try {
            decode_source(item.file,infer);
        } catch (const std::invalid_argument& error) {
            // No partial facts or project settings from a rejected file reach the workers.
            if (!options.onNonText || !options.previous.empty() || item.remove)
                throw std::invalid_argument(quote(path)+": "+error.what());
            if (options.inputs) options.inputs->reject(path,error.what());
            options.onNonText(path,error.what());
            continue;
        }
        // A cold transaction starts with an empty map and cannot delete
        // an unseen path. Only an update needs separate duplicate tracking.
        bool duplicate=options.previous.empty() ? files.contains(path) : !touched.insert(path).second;
        if (duplicate) throw std::invalid_argument("duplicate path: "+path);
        bool project=options.semantic && !project_provider(path).empty();
        if (!spool.records.empty()) {
            if (spool.partial() || item.remove || project || !open_page(options,files,spool,path))
                expand_pages(options,files,spool);
        }
        auto old=files.find(path);
        if (!options.semantic && !project_provider(path).empty() && extra_provider(path).empty())
            throw std::invalid_argument("project input requires --semantic");
        // A skipped input has no unit to invalidate. Its deletion changes only
        // the sidecar. Unknown deletions and duplicate frames remain invalid.
        if (options.inputs && !options.previous.empty() && old==files.end()) {
            bool skipped=options.inputs->forget(path);
            if (item.remove && skipped && item.file.text.empty()) continue;
        }
        if (item.remove) {
            if (old==files.end() || !item.file.text.empty()) throw std::invalid_argument("unknown deletion");
            if (old->second.lazy) hydrate(path,old->second,spool,options.semantic);
            spool.stable=spool.sameFacts=false;
            spool.reuseProviders=spool.reuseConsumers=false;
            seeds.insert(old->second.provides.begin(),old->second.provides.end());
            if (project) {
                spool.context.remove(path);
                projects_changed=true;
                csharp_projects_changed|=path.ends_with(".csproj");
            }
            if (options.semantic) changed.insert(family(path));
            if (options.probabilistic) profile::remove(spool,path);
            if (options.semantic) recovery.changed(path);
            files.erase(old);
            ++stats.deleted;
            continue;
        }
        if (!shell_template(path,item.file.text)) throw std::invalid_argument("unsupported template");
        stats.max_bytes=std::max(stats.max_bytes,item.file.text.size());
        auto digest=hash(item.file.text);
        if (spool.partial()) {
            // The first PUT names an existing non-project file. No earlier
            // frame can have changed its inherited settings. A second frame
            // expands the directory and restores any skipped projects.
            if (old->second.fingerprint==digest && !HeaderRecovery::watched(old->second)) continue;
            if (options.semantic) restore_settings(spool);
        }
        Project config;
        bool contextual=options.semantic && !project && uses_settings(item.file);
        if (contextual) config=spool.context.select(path);
        auto key=contextual?settings(config):0;
        if (old!=files.end() && old->second.fingerprint==digest && old->second.config==key) continue;
        if (options.semantic && !options.previous.empty()) recovery.changed(path);
        if (options.probabilistic && !project && !(plugin && plugin->parse)) {
            if (provider(path).empty() || v_source(item.file)) profile::replace(spool,item.file);
            else if (path.ends_with(".v")) profile::remove(spool,path);
        }
        if (options.workers>1) {
            if (!plugin && !project && !options.documentation && item.file.text.size()<=256u*1024) {
                // Reserve the key immediately so in-flight duplicates are rejected.
                files.try_emplace(path);
                pool.add(std::move(item.file),std::move(config),digest,key,save);
                continue;
            }
            pool.drain(save);
        }
        // C-family preprocessing masks comments before declaration extraction.
        std::optional<File> original;
        if (!plugin && options.documentation && options.semantic &&
            (provider(path)=="native-c" || provider(path)=="native-cpp")) original=item.file;
        auto facts=analyze(item.file,options,config);
        auto fresh=store_facts(original?*original:item.file,options,spool,digest,facts);
        fresh.config=key;
        recovery.collect(options,item.file,facts,fresh);
        if (old==files.end()) {
            spool.stable=spool.sameFacts=false;
            spool.reuseProviders=spool.reuseConsumers=false;
        } else if (old->second.lazy) {
            auto packed=hydrate(path,old->second,spool,options.semantic);
            fresh.priorFacts=old->second.slice;
            check_postings(spool,path,old->second,fresh,packed);
            if (spool.sameFacts && (packed!=spool.load(fresh.slice) || fresh.objc!=old->second.objc ||
                                    fresh.inferredV!=old->second.inferredV || fresh.needs!=old->second.needs))
                spool.sameFacts=false;
        }
        if (project) {
            projects_changed=true;
            csharp_projects_changed|=path.ends_with(".csproj");
        }
        if (options.semantic && (old==files.end() || old->second.exports!=fresh.exports ||
                                old->second.count!=fresh.count)) changed.insert(family(path));
        ++stats.parsed;
        if (old!=files.end()) {
            fresh.old=old->second.old;
            fresh.directoryEnd=old->second.directoryEnd;
            if (fresh.exports!=old->second.exports || fresh.count!=old->second.count ||
                fresh.errors!=old->second.errors || fresh.provides!=old->second.provides) {
                spool.stable=spool.sameFacts=false;
                if (!resolution::method_delta(path,fresh,facts,spool,options,seeds)) {
                    seeds.insert(old->second.provides.begin(),old->second.provides.end());
                    seeds.insert(fresh.provides.begin(),fresh.provides.end());
                }
            }
        } else if (!options.previous.empty()) seeds.insert(fresh.provides.begin(),fresh.provides.end());
        files.insert_or_assign(std::move(item.file.path),std::move(fresh));
    }
    pool.drain(save);
    if (spool.partial() && (!spool.sameFacts || !spool.stable || recovery.needs_directory()))
        expand_pages(options,files,spool);
    recovery.finish(files,spool,options,[&](const File& source,Unit& prior,Facts& result) {
        auto fresh=store_facts(source,options,spool,prior.fingerprint,result);
        fresh.config=prior.config;
        fresh.old=prior.old;
        fresh.directoryEnd=prior.directoryEnd;
        if (!options.previous.empty()) {
            spool.stable=spool.sameFacts=false;
            spool.reuseProviders=spool.reuseConsumers=false;
            changed.insert("cc");
            seeds.insert(fresh.provides.begin(),fresh.provides.end());
        }
        prior=std::move(fresh);
    });
    if (files.empty() && options.previous.empty()) throw std::invalid_argument("no supported sources");
    // Ordinal shifts, changed exports and project changes require all reverse
    // dependencies. Otherwise keep the untouched fact blocks compressed.
    if (projects_changed) spool.stable=spool.sameFacts=false;
    // With a single proven method edit the previous sites cover all callers.
    // Keep generic invalidation for module edits and uncertain declarations.
    if (spool.symbols && !spool.stable && touched.size()==1 && !changed.empty() &&
        resolution::rebind_member(files,spool,options,*touched.begin())) return;
    bool narrowed=spool.symbols && !spool.stable && consumers::narrow(files,spool,options.semantic,seeds,touched);
    if (spool.symbols && !spool.stable && !narrowed) {
        for (auto& [path,unit]:files)
            if (unit.lazy) hydrate(path,unit,spool,options.semantic);
    }
    if (options.semantic && (!changed.empty() || projects_changed)) {
        const bool isolated=narrowed && changed.contains("es") &&
                            consumers::independent_typescript(files,spool,options,touched);
        for (auto& [path,unit]:files) {
            if (!project_provider(path).empty()) {
                if (!spool.relative || projects_changed || spool.context.affected(path,touched))
                    unit.dirty=true;
                continue;
            }
            if (projects_changed && unit.config && (unit.config|1)!=settings(spool.context.select(path)))
                throw std::invalid_argument("supply project frames first and resend affected source: "+path);
            // A new subtype, header or module can resolve an old unknown site.
            auto group=family(path);
            // An assembly identity can alter candidates in another project.
            // Rebind C# from cached facts after project ownership changes.
            if (csharp_projects_changed && group=="native-csharp") unit.dirty=true;
            if ((group=="native-java" || (group=="es" && !isolated) || group=="cc") && changed.contains(group))
                unit.dirty=true;
        }
    }
    if (!narrowed) invalidate(files,std::move(seeds));
}

}
