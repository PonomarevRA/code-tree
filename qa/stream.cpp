// Check library-only behavior that cannot be reached through CLI options.
#include "stream.hpp"
#include <cstdlib>
#include <fstream>
#include <random>
#include <unistd.h>
#include <stdexcept>

namespace {
// A directory is a full view. Only explicit PUT/DEL streams can apply deltas.
void reject_partial_directory(const ct::fs::path& root) {
    ct::Options options;
    options.previous=root/"base";
    try {
        ct::directory(root,root/"next",options);
    } catch (const std::invalid_argument&) {
        return;
    }
    throw std::runtime_error("directory accepted a delta base");
}

// Deliver temporary buffers in reverse dependency order without an input directory.
void callbacks(const ct::fs::path& root) {
    int index=0;
    auto next=[&](ct::Change& item) {
        if (++index==1) item.file={"a.py","from b import f\ndef run(): f()"};
        else if (index==2) item.file={"b.py","def f(): pass"};
        else return false;
        return true;
    };
    auto activity=ct::ingest(next,root/"base",{{},{},true});
    ct::Snapshot snapshot(root/"base");
    snapshot.verify();
    if (activity.parsed!=2 || snapshot.sites()!=1 || snapshot.call(0).target==ct::unknown)
        throw std::runtime_error("callback binding failed");
}

// A non-replayable source must never be consulted when any pinned input is
// damaged. Distinct long names exercise the large-graph validation path.
void reject_damage_before_pull(const ct::fs::path& root) {
    auto base=root/"indexed",target=root/"rejected";
    ct::Options options;
    options.incremental=options.documentation=true;
    bool supplied=false;
    ct::ingest([&](ct::Change& item) {
        if (supplied) return false;
        supplied=true;
        item.file={"batch.py","# Documentation\ndef run(): pass\n"};
        std::mt19937 random(77);
        for (int i=0;i<5000;++i) {
            item.file.text+="def f";
            for (int j=0;j<80;++j) item.file.text+=char('a'+random()%26);
            item.file.text+="(): pass\n";
        }
        return true;
    },base,options);

    ct::Options update;
    update.previous=base;
    for (auto name:{"graph.ctg","facts.cti","symbols.cts","bindings.ctb","docs.ndjson"}) {
        auto file=base/name;
        // Flip a body byte away from the graph header and metadata, or a
        // companion footer. Restore it before testing the next artifact.
        auto size=ct::fs::file_size(file);
        auto offset=std::streamoff(ct::Text(name)=="graph.ctg"?size/2:size-1);
        std::fstream bytes(file,std::ios::binary|std::ios::in|std::ios::out);
        bytes.exceptions(std::ios::failbit|std::ios::badbit);
        bytes.seekg(offset);
        char last=char(bytes.get());
        bytes.seekp(offset).put(char(last^1)).flush();
        bool pulled=false,rejected=false;
        try {
            ct::ingest([&](ct::Change&) { pulled=true; return false; },target,update);
        } catch (const std::runtime_error&) {
            rejected=true;
        }
        bytes.seekp(offset).put(last).flush();
        if (!rejected || pulled || ct::fs::exists(target))
            throw std::runtime_error(std::string("invalid preflight for ")+name);
    }
    // Confirm the same transaction accepts the original, restored snapshot.
    ct::ingest([](ct::Change&) { return false; },target,update);
}

// Simulate atomic replacement after validation but before reusing cached bytes.
void replaced_base(const ct::fs::path& root) {
    auto base=root/"base", saved=root/"saved", revision=root/"new";
    auto swap=[&](ct::Change&) {
        ct::fs::rename(base,saved);
        ct::ingest([](ct::Change&) {return false;},base,{{},saved,true});
        ct::fs::rename(base/"graph.ctg",base/"temp");
        ct::fs::rename(base/"facts.cti",base/"graph.ctg");
        ct::fs::rename(base/"temp",base/"facts.cti");
        return false;
    };
    ct::ingest(swap,revision,{{},base,true});
    for (auto name:{"graph.ctg","facts.cti"}) {
        if (ct::Mapping(saved/name).view()!=ct::Mapping(revision/name).view())
            throw std::runtime_error("cache mapping changed during ingestion");
    }
}
}

// Use an isolated directory for the lifetime of both public API checks.
int main() {
    auto name=(ct::fs::temp_directory_path()/"ct-api-XXXXXX").string();
    if (!mkdtemp(name.data())) throw std::runtime_error("mkdtemp");
    try {
        callbacks(name);
        reject_partial_directory(name);
        replaced_base(name);
        reject_damage_before_pull(name);
    } catch (...) {
        ct::fs::remove_all(name);
        throw;
    }
    ct::fs::remove_all(name);
}
