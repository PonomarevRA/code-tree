#pragma once
#include "storage/catalog.hpp"
#include <exception>
#include <thread>
#include <utility>
#include <system_error>

namespace ct::storage {
// Validation never requests cancellation. Join even if the enclosing check
// throws during construction, before its error slots or mapped inputs expire.
class ValidationWorker {
    std::thread thread;
public:
    // Each lane starts at most once. Let the caller handle thread quotas.
    template<class Task> void start(Task task) {
        thread=std::thread(std::move(task));
    }
    // Explicit waits publish results. The destructor covers exceptional exits.
    void join() { if (thread.joinable()) thread.join(); }
    ~ValidationWorker() { join(); }
};

// Verify independent leaf ranges in parallel with the graph and secondary
// indexes. All lanes join before input. Each owns a distinct error slot.
class PageCheck {
    static constexpr size_t limit=3;
    std::array<std::exception_ptr,limit> errors{};
    std::array<ValidationWorker,limit> workers;

    // Each worker walks a disjoint set of pages. Restart at a checked
    // offset and require the exact frame count, padding and trailing bound.
    static void verify(const Spool& spool,size_t first,size_t stride) {
        for (size_t index=first;index<spool.pages.size();index+=stride) {
            auto start=spool.preceding(index).recordEnd;
            const auto& page=spool.pages[index];
            Reader records{spool.records.substr(start,page.recordEnd-start)};
            FactGroups validation;
            uint64_t digest=catalog::seed;
            size_t ordinal=index*FilePage::rows;
            auto count=std::min(FilePage::rows,spool.cached_files-ordinal);
            for (size_t n=0;n<count;++n) {
                auto record=records.text();
                digest=hash(record,digest);
                if (records.take(validation.advance(record.size())).find_first_not_of(char(0))!=Text::npos)
                    throw std::runtime_error("invalid fact padding");
            }
            records.end();
            if (digest!=page.digest) throw std::runtime_error("damaged fact page");
        }
    }

public:
    // Thread quotas may affect latency but never the set of checked pages.
    explicit PageCheck(const Spool& spool) {
        constexpr size_t minimum=8u<<20;
        if (spool.records.size()<minimum) {
            verify(spool,0,1);
            return;
        }
        size_t lanes=std::min({limit,spool.pages.size(),spool.records.size()/minimum});
        for (size_t lane=0;lane<lanes;++lane) {
            try {
                workers[lane].start([this,&spool,lane,lanes] {
                    try { verify(spool,lane,lanes); }
                    catch (...) { errors[lane]=std::current_exception(); }
                });
            } catch (const std::system_error&) {
                verify(spool,lane,lanes);
            }
        }
    }

    // Keep error storage alive until all writers have stopped.
    void finish() {
        for (auto& worker:workers) worker.join();
        for (auto& error:errors)
            if (error) std::rethrow_exception(error);
    }
};

// Continue a fingerprint without finalizing an intermediate window.
inline uint64_t hash_bytes(Text value,uint64_t state) {
    for (unsigned char c:value) state=(state^c)*1099511628211ULL;
    return state;
}

// Hash the logical byte stream. The length is mixed only once, exactly as
// in storage::hash for a contiguous input of the same size.
inline uint64_t graph_digest(codec::Range graph) {
    uint64_t state=14695981039346656037ULL;
    graph.visit([&](Text bytes){ state=hash_bytes(bytes,state); });
    return (state^graph.size())*1099511628211ULL;
}

// The graph and fact cache are independent immutable mappings. Their checks
// may overlap, but the worker must finish before the graph can be released.
// No callbacks run until load_cache has compared both results.
class GraphCheck {
    uint64_t result=0;
    std::exception_ptr failure;
    ValidationWorker worker;
public:
    explicit GraphCheck(codec::Range graph) {
        // Below this threshold dispatch can cost more than the entire pass.
        constexpr size_t minimum=256u<<10;
        if (graph.size()>=minimum) {
            try {
                worker.start([this,graph]{
                    try { result=graph_digest(graph); }
                    catch (...) { failure=std::current_exception(); }
                });
                return;
            } catch (const std::system_error&) {
                // A host with a strict thread quota can validate synchronously.
            }
        }
        result=graph_digest(graph);
    }
    GraphCheck(const GraphCheck&)=delete;
    GraphCheck& operator=(const GraphCheck&)=delete;
    uint64_t value() {
        worker.join();
        if (failure) std::rethrow_exception(failure);
        return result;
    }
};
}
