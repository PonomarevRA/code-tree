#include "native_tokens.hpp"
#include "fact_store.hpp"

namespace ct {
// Split after each opening and before each closing brace, even in literals.
// These are only hints. The native token table must confirm the actual pair.
// Bound both span arrays independently of the token row budget.
bool NativeTokenCache::partition(Text text) {
    if (text.size()>(1u<<20)) return false;
    work.clear();
    size_t start=0;
    auto append=[&](size_t end) {
        if (end==start) return true;
        if (work.size()==16384) return false;
        auto part=text.substr(start,end-start);
        work.push_back({storage::hash(part),Id(part.size()),part.find('#')!=Text::npos});
        start=end;
        return true;
    };
    for (size_t i=0;i<text.size();++i) {
        if (text[i]=='{' && !append(i+1)) return false;
        if (text[i]=='}' && !append(i)) return false;
    }
    return append(text.size());
}

// Trim equal spans from both ends. A changed directive in either revision
// could affect later tokens even if all braces still balance.
extra::TokenEdit NativeTokenCache::locate(Text text) const {
    size_t first=0,old=previous.size(),now=work.size();
    Id left=0,right=Id(text.size());
    while (first<old && first<now && previous[first]==work[first])
        left+=work[first++].size;
    while (first<old && first<now && previous[old-1]==work[now-1]) {
        --old;
        right-=work[--now].size;
    }
    if (left==right && first==old) return {};
    Id oldEnd=left;
    for (size_t i=first;i<old;++i) {
        if (previous[i].directive) return {};
        oldEnd+=previous[i].size;
    }
    auto range=methods.tokens.enclosing(text,left,oldEnd,right);
    if (!range.newEnd || text.substr(range.first,range.newEnd-range.first).find('#')!=Text::npos) return {};
    return range;
}

// The lexical table can be reused independently of method semantics.
// Disable method caching because a stream carries no trusted syntax tree.
Methods* NativeTokenCache::prepare(const File& file,uint64_t key) {
    // In unfinished C# a prefix may belong to a closing brace's column,
    // while the token offset points past that prefix. Do not carry either
    // side of such an edit into the next revision's column adjustment.
    bool unsafe=file.path.ends_with(".cs") &&
        (file.text.find("@}")!=Text::npos || file.text.find("$}")!=Text::npos);
    if (unsafe || !partition(file.text)) {
        path.clear();
        return nullptr;
    }
    extra::TokenEdit range;
    if (path==file.path && key==settings) range=locate(file.text);
    methods.begin({},0,ignored);
    methods.tokens.begin(range,measured);
    path=file.path;
    settings=key;
    previous.swap(work);
    return &methods;
}
}
