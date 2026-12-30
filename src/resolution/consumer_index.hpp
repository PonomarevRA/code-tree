#pragma once
#include "fact_store.hpp"

namespace ct::storage {
// Preserve name fingerprints before the parser releases its lexical facts.
void capture_calls(Unit& unit,Spool& spool,Text path,Text references);

// Compare the newly parsed keys with the prior hydrated row, before either
// side releases its owned strings. Insertions and removals invalidate both.
void check_postings(Spool& spool,const std::string& path,const Unit& old,
                    const Unit& fresh,Text packed);

// Accumulate possible consumers in the pinned directory's original file
// order. A miss is definitive only when this revision carries the index.
// Fresh input rows have no priorFile and must be checked separately.
bool consumer_candidates(Spool& spool,Text key,std::set<Id>& priorFiles);
}
