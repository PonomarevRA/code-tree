#pragma once
#include "wire.hpp"
#include "token_cache.hpp"
#include <unordered_map>
#include <utility>

namespace ct {
// Native facts for a single method are meaningful only in their original
// file-local ordinal space. A live syntax session validates the outer context.
struct MethodRange {
    uint64_t first,last;
    static uint64_t position(Id line,Id column) { return (uint64_t(line)<<32)|column; }
    template<class Token> static MethodRange span(const Token& begin,const Token& end) {
        return {position(begin.line,begin.column),position(end.line,end.column)};
    }
    bool operator==(const MethodRange&) const=default;
};

struct MethodStats {
    size_t analyzed=0,reused=0,typedAnalyzed=0,typedReused=0;
};

class Methods {
    struct Row {
        MethodRange span;
        std::string bytes;
        std::vector<std::string> needs;
        size_t cost;
        Id offset,count,owner;
    };
    using Rows=std::unordered_map<uint64_t,Row>;
    Rows old,current;
    MethodRange modified{};
    size_t left=0;
    MethodStats* stats=nullptr;

    // A row contains only facts and dependency keys, never method source.
    void store(uint64_t key,Row row) {
        size_t total=sizeof(Row)+64+row.bytes.size();
        for (auto& name:row.needs) total+=sizeof(std::string)+name.size();
        if (total>left) return;
        left-=total;
        current.emplace(key,std::move(row));
    }

public:
    extra::TokenCache tokens;

    // Move the last generation aside only on a proven body-only edit.
    void begin(MethodRange edit,size_t allowance,MethodStats& metrics) {
        old.clear();
        if (edit.first) old.swap(current);
        current.clear();
        modified=edit;
        left=allowance;
        stats=&metrics;
    }
    void finish() { old.clear(); }

    // Calls and typed accesses are independent passes. Access chains store
    // absolute row numbers, so a shifted prefix requires fresh typed analysis.
    template<class Keys,class Analyze>
    void collect(Id id,MethodRange range,Writer& output,Keys& needs,size_t& budget,
                 Analyze analyze,Id* offset=nullptr,Id owner=0) {
        const auto key=(uint64_t(id)<<1)|(offset!=nullptr);
        auto found=old.find(key);
        if (found!=old.end() && (range.last<modified.first || range.first>modified.last)) {
            auto& row=found->second;
            if (range==row.span && row.cost<=budget && row.owner==owner && (!offset || *offset==row.offset)) {
                output.data+=row.bytes;
                needs.insert(row.needs.begin(),row.needs.end());
                budget-=row.cost;
                if (offset) *offset+=row.count;
                ++(offset?stats->typedReused:stats->reused);
                store(key,std::move(row));
                return;
            }
        }
        ++(offset?stats->typedAnalyzed:stats->analyzed);
        const auto start=output.data.size(),before=budget;
        const Id index=offset?*offset:0;
        if (left<sizeof(Row)+64) { analyze(); return; }
        // Isolate this body's dependencies, including repeated references to
        // keys that earlier methods also require.
        Keys outer;
        outer.swap(needs);
        analyze();
        auto length=output.data.size()-start;
        if (length<=left && needs.size()<=left/sizeof(std::string)) {
            Row row{range,output.data.substr(start),{},before-budget,index,offset?*offset-index:0,owner};
            row.needs.assign(needs.begin(),needs.end());
            store(key,std::move(row));
        }
        outer.merge(needs);
        needs.swap(outer);
    }
};

// A null cache is the unchanged streaming or unsupported-language path.
inline std::vector<extra::Token> tokenize(std::string_view input,extra::Language lang,Methods* methods) {
    if (methods) return methods->tokens.read(input,lang);
    return extra::Lexer(input,lang).run();
}
}
