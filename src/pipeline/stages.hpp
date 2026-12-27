#pragma once
#include "fact_store.hpp"

namespace ct::pipeline {
// Each stage borrows the same transaction. Only commit publishes output.
void consume(NextChange next,const Options&,storage::Files&,storage::Spool&,Activity&);
void resolve(storage::Files&,storage::Spool&,const Options&,Activity&,const fs::path&,storage::Bound&);
std::function<std::string(Counts)> metadata(const storage::Files&,const Options&,storage::Spool&);
void commit(storage::Files&,storage::Spool&,const Options&,Activity&,const fs::path&);
}
