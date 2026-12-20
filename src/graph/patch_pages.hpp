#pragma once
#include "../snapshot.hpp"

namespace ct::patch {
// Edits arrive in row order. Keep one mutable page per table and retain
// only compressed replacements until directory offsets are known.
template<class T> class Pages {
    const Table<T>& table;
    size_t count;
    codec::Replacements& edits;
    std::array<T,codec::rows> page;
    size_t first=SIZE_MAX,length=0;
public:
    Pages(const Table<T>& table,size_t count,codec::Replacements& edits):
        table(table),count(count),edits(edits) {}

    // A degree change need not change the raw sequence of incoming slots.
    void flush() {
        if (!length) return;
        std::string data;
        Text bytes(reinterpret_cast<const char*>(page.data()),length*sizeof(T));
        codec::block(data,bytes,sizeof(T),table.padded());
        size_t index=first/codec::rows;
        std::string prior;
        if (data!=table.directory().range(index).load(prior,codec::rows*sizeof(T)*2+32)) edits.push_back({index,std::move(data)});
        length=0;
    }

    // A short last page is valid. The returned slice lasts until the next
    // page change, so callers finish each batch before requesting another.
    std::span<T> slice(size_t row,size_t requested) {
        if (row>=count) throw std::runtime_error("patch row outside table");
        size_t start=row-row%codec::rows;
        if (start!=first || !length) {
            flush();
            first=start;
            length=std::min(count-start,codec::rows);
            table.copy_rows(start,{page.data(),length});
        }
        size_t offset=row-first;
        return {page.data()+offset,std::min(requested,length-offset)};
    }

    void set(size_t row,const T& value) {
        slice(row,1).front()=value;
    }

    // Always read the old mapping. This is safe even when a shift spans
    // overlapping rows in either direction and crosses block boundaries.
    void copy(size_t source,size_t destination,size_t rows) {
        while (rows) {
            auto batch=slice(destination,rows);
            table.copy_rows(source,batch);
            source+=batch.size();
            destination+=batch.size();
            rows-=batch.size();
        }
    }
};
}
