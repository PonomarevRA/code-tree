#pragma once
#include "pipeline/stages.hpp"
#include <condition_variable>
#include <thread>
#include <mutex>

namespace ct::pipeline {
// One lane owns one input and one result. Only the producer reads project
// settings, touches the spool and publishes units, in submission order.
struct ScanLane {
    using Parser=Facts (*)(File&,const Options&,const Project&);
    File file;
    Project config;
    Facts facts;
    uint64_t digest=0,key=0;
    std::exception_ptr error;
private:
    std::mutex mutex;
    std::condition_variable signal;
    bool busy=false,stop=false;
    std::thread worker;

    // Wait without polling. The lane is exclusively owned by this thread
    // between submission and completion, including on parser exceptions.
    void run(Parser parse,const Options& options) {
        std::unique_lock lock(mutex);
        for (;;) {
            signal.wait(lock,[this]{return busy || stop;});
            if (stop) return;
            lock.unlock();
            try { facts=parse(file,options,config); }
            catch (...) { error=std::current_exception(); }
            lock.lock();
            busy=false;
            signal.notify_one();
        }
    }
public:
    ScanLane(Parser parse,const Options& options)
        :worker([this,parse,&options]{run(parse,options);}) {}
    ~ScanLane() {
        {
            std::lock_guard lock(mutex);
            stop=true;
        }
        signal.notify_one();
        worker.join();
    }
    void submit() {
        std::lock_guard lock(mutex);
        busy=true;
        signal.notify_one();
    }
    void wait() {
        std::unique_lock lock(mutex);
        signal.wait(lock,[this]{return !busy;});
        if (error) std::rethrow_exception(error);
    }
};

// Fixed ring. A large input runs alone to avoid multiplying the lexer peak.
// No work queue, futures or new thread objects are allocated per source.
class ScanPool {
    std::vector<std::unique_ptr<ScanLane>> lanes;
    size_t first=0,pending=0;
public:
    ScanPool(ScanLane::Parser parse,const Options& options) {
        if (options.workers<2 || options.documentation) return;
        for (unsigned i=0;i<options.workers;++i)
            lanes.push_back(std::make_unique<ScanLane>(parse,options));
    }

    // Consume the oldest job before recycling its slot.
    template<class Save> void collect(Save& save) {
        auto& lane=*lanes[first];
        lane.wait();
        save(lane);
        first=(first+1)%lanes.size();
        --pending;
    }
    template<class Save> void drain(Save& save) {
        while (pending) collect(save);
    }

    // Callers must drain before changing project settings or processing large inputs.
    template<class Save> void add(File file,Project config,uint64_t digest,uint64_t key,Save& save) {
        if (pending==lanes.size()) collect(save);
        auto& lane=*lanes[(first+pending)%lanes.size()];
        lane.file=std::move(file);
        lane.config=std::move(config);
        lane.digest=digest;
        lane.key=key;
        lane.submit();
        ++pending;
    }
};
}
