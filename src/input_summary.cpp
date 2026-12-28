#include "input_summary.hpp"
#include "archive/format.hpp"
#include <iostream>
#include <optional>

namespace ct {
namespace {
constexpr Text magic="CTINPUT1";
constexpr size_t limit=32u<<20;
using archive::bytes;
using archive::digest;
using archive::Handle;

// Keep the report outside the artifact directory and outside the archive bytes.
fs::path companion(fs::path path) {
    while (!path.has_filename() && path.has_relative_path()) path=path.parent_path();
    if (path.filename()=="." || path.filename()=="..") path=fs::canonical(path);
    return path.parent_path()/("."+path.filename().string()+".ctinputs");
}

// Bind even a byte-identical rebuild to its own file. A detached copy, changed
// generation or interrupted replacement must never inherit a stale zero count.
uint64_t identity(const fs::path& path,uint64_t expected) {
    bool packed=fs::is_regular_file(fs::symlink_status(path));
    auto artifact=packed?path:path/"graph.ctg";
    Handle file(artifact,O_RDONLY);
    if (packed) file.lock(LOCK_SH);
    auto info=file.require_path(artifact);
    uint64_t generation=packed?archive::current(file,file.size()).generation:0;
    if (expected && generation!=expected) throw std::runtime_error("stale input inventory");
#ifdef __APPLE__
    auto modified=info.st_mtimespec;
#else
    auto modified=info.st_mtim;
#endif
    std::array<uint64_t,6> fields={uint64_t(info.st_dev),uint64_t(info.st_ino),uint64_t(info.st_size),
                                    uint64_t(modified.tv_sec),uint64_t(modified.tv_nsec),generation};
    return digest(bytes(fields));
}

// Read a bounded, checksummed local record without accepting a link, FIFO or device.
std::string read_record(const Handle& file) {
    auto size=file.size(true);
    if (size<magic.size()+24 || size>limit) throw std::runtime_error("bad inventory length");
    std::string data(size,'\0');
    file.read(0,data.data(),data.size());
    Text payload(data.data(),data.size()-8);
    if (!payload.starts_with(magic) || bytes(digest(payload))!=Text(data).substr(payload.size()))
        throw std::runtime_error("bad inventory checksum");
    return data;
}

// Encode scalar values in the same little-endian order as the native formats.
uint64_t read_value(Reader& reader) {
    uint64_t value;
    std::memcpy(&value,reader.take(sizeof(value)).data(),sizeof(value));
    return value;
}
}

// Use two path fingerprints solely to reconcile PUT/DEL, without retaining
// names or source text. These are not a confidentiality or authentication key.
InputSummary::Key InputSummary::key(Text path) {
    return {digest(path),digest(std::string(path.rbegin(),path.rend()))};
}

// Classify decoder errors into fixed codes. Never persist exception messages.
void InputSummary::reject(Text path,Text reason) {
    auto category=Reason::other;
    if (reason=="binary source") category=Reason::binary;
    else if (reason.starts_with("invalid UTF-8")) category=Reason::utf8;
    else if (reason=="truncated wide code unit" || reason.find("UTF-16")!=Text::npos ||
             reason.find("UTF-32")!=Text::npos) category=Reason::wide;
    if (!skipped.emplace(key(path),category).second)
        throw std::invalid_argument("duplicate skipped input");
}

// Unknown inventories cannot authorize deletion of an absent graph unit.
bool InputSummary::forget(Text path) {
    return known && !skipped.empty() && skipped.erase(key(path));
}

// Old snapshots and damaged records remain readable. A partial inventory
// never reaches the caller, even if only the final record is malformed.
InputSummary InputSummary::load(const fs::path& snapshot,uint64_t generation) {
    InputSummary result;
    try {
        auto data=read_record(Handle(companion(snapshot),O_RDONLY));
        result.original=digest(data);
        result.hadRecord=true;
        Reader reader{Text(data).substr(magic.size(),data.size()-magic.size()-8)};
        if (read_value(reader)!=identity(snapshot,generation))
            throw std::runtime_error("stale input inventory");
        auto count=read_value(reader);
        if (count==UINT64_MAX) {
            result.known=false;
            return result;
        }
        result.accepted=count;
        if (result.accepted>UINT32_MAX) throw std::runtime_error("invalid input count");
        while (!reader.empty()) {
            Key path{read_value(reader),read_value(reader)};
            auto reason=Reason(uint8_t(reader.take(1).front()));
            if (reason>=Reason::count || !result.skipped.emplace(path,reason).second)
                throw std::runtime_error("bad skipped input");
        }
    } catch (const std::runtime_error&) {
        result.known=false;
        result.skipped.clear();
    }
    return result;
}

// All in-place CLI writers reserve the same companion inode before publication.
// Never open or wait on the archive here. Pack must validate its input before
// taking any destination archive lock, including a shared one.
std::shared_ptr<archive::Handle> InputSummary::reserve_pack(const fs::path& snapshot) {
    auto target=companion(snapshot);
    if (!fs::is_regular_file(fs::symlink_status(target))) return {};
    auto record=std::make_shared<Handle>(target,O_RDONLY);
    record->lock(LOCK_EX|LOCK_NB);
    record->require_path(target);
    return record;
}

// A skipped-only edit can leave CTARC unchanged. Revalidate the exact inventory
// read before consuming the stream, including transitions from an unknown base.
std::shared_ptr<archive::Handle> InputSummary::reserve_update(const fs::path& snapshot) const {
    auto record=reserve_pack(snapshot);
    if (hadRecord && (!record || digest(read_record(*record))!=original))
        throw std::runtime_error("stale input inventory");
    if (!hadRecord && record) {
        // An unrelated or damaged record cannot establish coverage. A new valid
        // one means another writer published during this transaction.
        try { read_record(*record); }
        catch (const std::runtime_error&) { return {}; }
        throw std::runtime_error("stale input inventory");
    }
    return record;
}

// An inventory-only operation has not modified CTARC and may safely fail.
// A real graph commit cannot be retried. Its changed identity already rules
// out the previous companion, so report unknown on an auxiliary write failure.
void InputSummary::save(const fs::path& snapshot,uint64_t generation,bool inventoryOnly) const {
    try {
        auto target=companion(snapshot);
        // A pack from an older snapshot may leave every archive byte unchanged.
        // Invalidate an existing inventory even when the generation did not move.
        bool exists=fs::exists(fs::symlink_status(target));
        if (!known && !exists) return;
        if (skipped.size()>(limit-32)/17) throw std::length_error("inventory too large");
        auto stamp=identity(snapshot,generation);
        std::string data(magic);
        data+=bytes(stamp);
        data+=bytes(known?uint64_t(accepted):UINT64_MAX);
        for (auto& [path,reason]:skipped) {
            data+=bytes(path.first);
            data+=bytes(path.second);
            data+=char(reason);
        }
        data+=bytes(digest(data));
        std::optional<Handle> old;
        if (exists) {
            old.emplace(target,O_RDONLY);
            if (read_record(*old)==data) return;
        }
        archive::Stage stage(target);
        Handle output(stage.ready(),O_WRONLY|O_CREAT|O_EXCL);
        output.write(0,data);
        output.finish();
        if (old) {
            old->require_path(target);
            if (identity(snapshot,generation)!=stamp || ::rename(stage.ready().c_str(),target.c_str()))
                throw std::runtime_error("cannot replace inventory");
        } else stage.publish(target);
    } catch (const std::exception&) {
        if (inventoryOnly) throw std::runtime_error("cannot publish input inventory");
        std::cerr << "{\"inputSummary\":\"unknown\"}\n";
    }
}
}
