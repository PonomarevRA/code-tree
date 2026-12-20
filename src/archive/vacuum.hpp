#pragma once
#include "archive/format.hpp"

namespace ct::archive {
// Open and pin the file before handing off to a worker. Keep the descriptor
// through publication so a new file with the same generation cannot win by ABA.
struct VacuumJob {
    fs::path path;
    Handle source;
    Root root;
    uint64_t size;
    VacuumMode mode;

    VacuumJob(const fs::path& file,VacuumMode requested,uint64_t expected=0);
    // Run once on the worker, which owns this descriptor and its locks.
    ArchiveVacuum run();
};
}
