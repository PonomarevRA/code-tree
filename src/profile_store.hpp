#pragma once
#include "fact_store.hpp"
#include "profile_data.hpp"
#include <iosfwd>

namespace ct::profile {
using storage::Spool;
std::string language(Text path);
Evidence decode(Text packed);
void load(const fs::path& folder,const Snapshot& graph,Spool& spool);
void remove(Spool& spool,const std::string& path);
void replace(Spool& spool,const File& file);
WriteStats save(const fs::path& folder,const fs::path& previous,Spool& spool);
void render(const fs::path& folder,double threshold,std::ostream& out,const fs::path& calibration={});
// Return the validated mapping so archive writers never reopen the profile by name.
std::unique_ptr<Mapping> verify(const fs::path& folder,const Snapshot& graph);
}
