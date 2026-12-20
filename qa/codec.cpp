// Unit tests for compressed pages and legacy-independent corruption handling.
#include "codec.hpp"
#include <iostream>
#include <random>
#include <stdexcept>
#include <vector>
#include <cstring>

namespace {
using namespace ct::codec;

// Assertions must remain active in the production optimization profile.
void require(bool ok) {
    if (!ok) throw std::runtime_error("codec regression");
}

// Exercise the minimum and maximum block sizes including a partially filled last block.
void roundtrip(const std::vector<Word>& input,size_t fields) {
    Bytes raw(reinterpret_cast<const char*>(input.data()),input.size()*sizeof(Word));
    auto encoded=numbers(raw,fields*4);
    Bytes stream=encoded;
    Directory table;
    size_t count=input.size()/fields;
    table.take(stream,(count+rows-1)/rows);
    require(stream.empty());
    std::vector<Word> result(input.size());
    for (size_t i=0;i<count;i+=rows)
        decode(table.block(i/rows),std::min(count-i,rows),fields*4,std::span(result).subspan(i*fields));
    require(result==input);
}

// Mix sentinels, duplicate runs, signed boundaries and high entropy words.
void test_numbers() {
    std::mt19937 random(941);
    for (size_t fields:{1,6,11}) {
        for (size_t count:{0,1,2,127,255,256,257,513,4097}) {
            std::vector<Word> input(fields*count);
            roundtrip(input,fields);
            for (auto& value:input) value=random();
            roundtrip(input,fields);
            for (size_t i=0;i<input.size();++i)
                input[i]=i%7==0 ? UINT32_MAX : Word(i/3);
            roundtrip(input,fields);
        }
    }
}

// Keep old views alive across lazy reads, empty logical pages and strings longer than two pages.
void test_pool() {
    std::string pool;
    std::vector<std::pair<Word,std::string>> originals;
    for (size_t i=0;i<5000;++i) {
        std::string item="qualified.type.name_"+std::to_string(i);
        if (i%137==0) item=std::string("аб\0x",6);
        if (i==73) item.clear();
        if (i==513) item.assign(page*4+27,'z');
        originals.emplace_back(Word(pool.size()),item);
        Word n=Word(item.size());
        pool.append(reinterpret_cast<const char*>(&n),4);
        pool+=item;
    }
    auto encoded=strings(pool);
    Bytes stream=encoded;
    StringPages reader;
    reader.take(stream,pool.size());
    require(stream.empty());
    std::vector<Bytes> saved;
    for (auto& [offset,expected]:originals) saved.push_back(reader.text(offset));
    for (size_t i=0;i<saved.size();++i) require(saved[i]==originals[i].second);
}

// Cover raw fallback, multiple windows, short last frames and truncated lengths.
void test_records() {
    std::mt19937 random(402);
    for (size_t n:{0,1,4,16383,16384,16385,65537}) {
        std::string data(n,'a');
        require(unpack_record(pack_record(data))==data);
        for (auto& byte:data) byte=char(random());
        auto packed=pack_record(data);
        require(unpack_record(packed)==data);
        if (!n) continue;
        packed.pop_back();
        bool failed=false;
        try { unpack_record(packed); }
        catch (const std::runtime_error&) { failed=true; }
        require(failed);
    }
}

// Carry positive and negative offset changes across directory windows. The
// indirect reader rejects any attempt to fetch a whole section in one call.
void test_splice() {
    constexpr size_t count=1030;
    std::vector<Word> words(count*rows,0);
    auto encode=[&] {
        return numbers(Bytes(reinterpret_cast<const char*>(words.data()),words.size()*4),4);
    };
    auto fill=[&](size_t page,bool clear) {
        for (size_t i=0;i<rows;++i) words[page*rows+i]=clear?0:Word(i*i*131);
    };
    fill(512,false);
    auto original=encode();
    Range::Read reader=[&](uint64_t offset,char* out,size_t n) {
        require(n<=16384 && offset+n<=original.size());
        std::memcpy(out,original.data()+offset,n);
    };
    Range input(reader,original.size());
    Directory old;
    old.take(input,count);
    fill(511,false);
    fill(512,true);
    fill(1023,false);
    auto expected=encode();
    Bytes bytes=expected;
    Directory changed;
    changed.take(bytes,count);
    Replacements edits;
    for (size_t i:{511,512,1023}) edits.push_back({i,std::string(changed.block(i))});
    std::string output;
    old.splice(edits,[&](Bytes part){ output.append(part); });
    require(output==expected);
}

// Reject malformed data even when the caller has not requested a full file checksum.
void test_damage() {
    for (auto invalid:std::vector<std::string>{
        "", "\3", "\1\200", "\1\200\200\200\200\020", "\2\200\1\1",
        std::string("\2\200\0\0",4), std::string("\1\0\0",3)}) {
        Word result;
        bool failed=false;
        try { decode(invalid,1,4,std::span(&result,1)); }
        catch (const std::runtime_error&) { failed=true; }
        require(failed);
    }
}
}

// Standalone test runner for make test and sanitizer builds.
int main() {
    try {
        test_numbers();
        test_pool();
        test_records();
        test_splice();
        test_damage();
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
