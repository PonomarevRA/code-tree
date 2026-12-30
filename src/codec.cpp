#include "codec.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <stdexcept>

namespace ct::codec {
namespace {
// Check before consuming each field. Encoded lengths are untrusted on read.
Bytes take_bytes(Bytes& data,size_t count) {
    if (count>data.size()) throw std::runtime_error("truncated compressed block");
    auto chunk=data.substr(0,count);
    data.remove_prefix(count);
    return chunk;
}

// Unaligned scalar fields are copied to a live object before use.
template<class T> T read(Bytes& data) {
    T value;
    std::memcpy(&value,take_bytes(data,sizeof(T)).data(),sizeof(T));
    return value;
}
template<class T> void append(std::string& out,T value) {
    out.append(reinterpret_cast<const char*>(&value),sizeof(T));
}

// Reserve the table of offsets once, keeping offsets valid across reallocations.
class Writer {
    size_t next=0;
public:
    std::string data;
    explicit Writer(size_t count):data((count+1)*sizeof(uint64_t),'\0') {}
    void mark() {
        uint64_t offset=data.size();
        std::memcpy(data.data()+next*sizeof(offset),&offset,sizeof(offset));
        ++next;
    }
};

// Store seven bits per byte. Small forward or backward changes cost one byte.
void varint(std::string& out,Word value) {
    while (value>=128) {
        out.push_back(char((value&127)|128));
        value>>=7;
    }
    out.push_back(char(value));
}

// A fifth byte may use at most four payload bits, with no continuation.
Word integer(Bytes& bytes) {
    Word value=0;
    for (unsigned shift=0;shift<32;shift+=7) {
        Word b=read<uint8_t>(bytes);
        if (shift==28 && b>15) throw std::runtime_error("oversized integer");
        value|=(b&127)<<shift;
        if (b<128) return value;
    }
    throw std::runtime_error("unterminated integer");
}

// Emit up to 128 literal bytes per token. The high bit distinguishes copies.
void literals(std::string& out,Bytes input) {
    while (!input.empty()) {
        size_t n=std::min<size_t>(128,input.size());
        out.push_back(char(n-1));
        out.append(take_bytes(input,n));
    }
}

// Block-local LZ77. Only the last candidate for each four-byte hash is tried.
// Distance is bounded by the block size, with no history shared across blocks.
std::string compress(Bytes input) {
    std::array<uint16_t,2048> last{};
    std::string result;
    size_t start=0,i=0;
    while (i+4<=input.size()) {
        auto cursor=input.substr(i);
        Word key=(read<Word>(cursor)*2654435761u)>>21;
        size_t prev=last[key];
        last[key]=uint16_t(i+1);
        if (!prev || std::memcmp(input.data()+prev-1,input.data()+i,4)!=0) {
            ++i;
            continue;
        }
        --prev;
        size_t n=4;
        while (n<131 && i+n<input.size() && input[prev+n]==input[i+n]) ++n;
        literals(result,input.substr(start,i-start));
        result.push_back(char(128+n-4));
        append(result,uint16_t(i-prev));
        i+=n;
        start=i;
    }
    literals(result,input.substr(start));
    return result;
}

// Graph pages have many near-identical rows. Probe a short chain including
// positions inside earlier matches, without introducing a new token format.
class PageMatcher {
    static constexpr size_t capacity=rows*16*5;
    static_assert(capacity>=2*page && capacity<UINT16_MAX);
    std::array<uint16_t,4096> heads{};
    std::array<uint16_t,capacity> links;
    Bytes input;
    struct Match { size_t length=0,distance=0; };

    size_t key(size_t i) const {
        auto cursor=input.substr(i);
        return (read<Word>(cursor)*2654435761u)>>20;
    }
    // A link is only followed after insertion. Zero terminates each chain.
    void insert(size_t i) {
        auto& head=heads[key(i)];
        links[i]=head;
        head=uint16_t(i+1);
    }
    Match find(size_t i) const {
        Match best;
        size_t limit=std::min<size_t>(131,input.size()-i);
        size_t next=heads[key(i)];
        for (unsigned probes=0;next && probes<12;++probes) {
            size_t pos=next-1;
            next=links[pos];
            if (std::memcmp(input.data()+pos,input.data()+i,4)!=0) continue;
            size_t n=4;
            while (n<limit && input[pos+n]==input[i+n]) ++n;
            if (n>best.length) best={n,i-pos};
            if (n==limit) break;
        }
        return best;
    }
public:
    explicit PageMatcher(Bytes bytes):input(bytes) {}
    // Delay a short match by one literal when the next match saves more.
    std::string encode() {
        if (input.size()>capacity) throw std::logic_error("oversized graph page");
        std::string result;
        size_t start=0,i=0;
        while (i+4<=input.size()) {
            auto match=find(i);
            insert(i);
            if (!match.length || (match.length<64 && i+5<=input.size() &&
                                  find(i+1).length>match.length+1)) {
                ++i;
                continue;
            }
            literals(result,input.substr(start,i-start));
            result.push_back(char(128+match.length-4));
            append(result,uint16_t(match.distance));
            start=i+match.length;
            for (++i;i<start && i+4<=input.size();++i) insert(i);
            i=start;
        }
        literals(result,input.substr(start));
        return result;
    }
};

// Never enlarge a block over the original single-candidate encoder.
std::string graph_compress(Bytes bytes) {
    auto fast=compress(bytes);
    if (bytes.size()<64) return fast;
    auto dense=PageMatcher(bytes).encode();
    if (dense.size()<fast.size()) return dense;
    return fast;
}

// Copies may overlap, e.g. a repeated byte with distance one. Check the
// available space before writing each token, including on untrusted input.
size_t expand_into(Bytes input,std::span<char> out) {
    size_t used=0;
    while (!input.empty()) {
        auto tag=read<uint8_t>(input);
        size_t count=(tag&127)+(tag<128 ? 1 : 4);
        if (count>out.size()-used) throw std::runtime_error("oversized LZ block");
        if (tag<128) {
            std::memcpy(out.data()+used,take_bytes(input,count).data(),count);
        } else {
            size_t distance=read<uint16_t>(input);
            if (!distance || distance>used) throw std::runtime_error("invalid LZ distance");
            for (size_t i=0;i<count;++i) out[used+i]=out[used+i-distance];
        }
        used+=count;
    }
    return used;
}

// Some table codecs only know an upper bound until the last token.
void expand(Bytes input,size_t limit,std::string& out) {
    out.resize(limit);
    out.resize(expand_into(input,out));
}

// Subtract in unsigned arithmetic so the unknown sentinel and wraparound
// round-trip exactly. ZigZag maps a small negative difference to a small odd word.
std::string columns(Bytes input,size_t width) {
    std::string result;
    for (size_t col=0;col<width;col+=sizeof(Word)) {
        Word previous=0;
        for (size_t i=col;i<input.size();i+=width) {
            auto cursor=input.substr(i);
            Word value=read<Word>(cursor);
            Word delta=value-previous;
            varint(result,(delta<<1)^(0u-(delta>>31)));
            previous=value;
        }
    }
    return result;
}
}

// Each frame stores two 16-bit lengths. Equal lengths mean a literal frame.
// Keeping each window below 64 KiB also bounds the LZ match distance.
constexpr size_t record_window=16384;
std::string pack_record(Bytes input) {
    std::string encoded;
    while (!input.empty()) {
        auto raw=take_bytes(input,std::min(record_window,input.size()));
        auto compressed=compress(raw);
        Bytes chosen=compressed.size()<raw.size() ? Bytes(compressed) : raw;
        append(encoded,uint16_t(raw.size()));
        append(encoded,uint16_t(chosen.size()));
        encoded.append(chosen);
    }
    return encoded;
}

// Archives store one independent frame per compressed chunk. Reject trailing
// data here instead of accepting a second frame from an adjacent extent.
void unpack_frame(Bytes encoded,std::span<char> output) {
    auto size=read<uint16_t>(encoded),stored=read<uint16_t>(encoded);
    if (!stored || stored>size || size>record_window || size!=output.size() || stored!=encoded.size())
        throw std::runtime_error("invalid archive frame");
    if (stored==size) {
        std::memcpy(output.data(),encoded.data(),size);
    } else if (expand_into(encoded,output)!=size) {
        throw std::runtime_error("short cache block");
    }
}

// Never allocate from a claimed total length. Check each decoded frame in isolation.
std::string unpack_record(Bytes encoded) {
    std::string result,scratch;
    while (!encoded.empty()) {
        auto size=read<uint16_t>(encoded),stored=read<uint16_t>(encoded);
        if (!stored || stored>size || size>record_window) throw std::runtime_error("bad cache block");
        auto bytes=take_bytes(encoded,stored);
        if (size==stored) result.append(bytes);
        else {
            expand(bytes,size,scratch);
            if (scratch.size()!=size) throw std::runtime_error("short cache block");
            result.append(scratch);
        }
    }
    return result;
}

// Each table instance gets a unique cache key. Reusing a mapped address after
// close must never expose an earlier snapshot to a new reader on the same thread.
uint64_t generation() {
    static std::atomic<uint64_t> next{1};
    return next.fetch_add(1,std::memory_order_relaxed);
}

uint64_t Directory::offset(size_t i) const {
    return section_.field<uint64_t>(i*sizeof(uint64_t));
}

// Access only the first and last entry at open. Interior bounds are checked on demand.
void Directory::take(Bytes& body,size_t blocks) {
    Range rest(body);
    take(rest,blocks);
    body=rest.mapped();
}

void Directory::take(Range& body,size_t blocks) {
    blocks_=blocks;
    overflow_={};
    size_t index=(blocks+1)*sizeof(uint64_t);
    if (body.size()<index) throw std::runtime_error("short section directory");
    section_=body;
    auto end=offset(blocks);
    if (offset(0)!=index || end<index) throw std::runtime_error("invalid section directory");
    section_=body.take(end);
}

Bytes Directory::block(size_t index) const {
    return range(index).mapped();
}

// Check every referenced slot as well as the sparse index. A forged entry
// must not silently hide an ordinary page, even after a checksum rewrite.
void Directory::take_overflow(Range& body,size_t count,size_t limit) {
    overflow_.take(body,protected_pages(count),limit);
    std::string scratch;
    for (size_t i=0;i<overflow_.size();++i) {
        auto record=overflow_.entry(i);
        auto bytes=slots(record.page).load(scratch,limit);
        auto first=record.page-record.page%edge_group;
        if (bytes.size()==record.size || edge_reserve(slots(first,edge_group).size()))
            throw std::runtime_error("invalid edge redirect group");
        if (bytes.empty() || bytes.size()%32 || uint8_t(bytes.front())!=EdgeOverflow::marker ||
            bytes.find_first_not_of(char(0),1)!=Bytes::npos)
            throw std::runtime_error("invalid edge redirect slot");
    }
}

// A direct page needs no sparse lookup, including on the common legacy path.
Range Directory::range(size_t index) const {
    auto slot=slots(index);
    if (!overflow_.size() || slot.empty() || slot.field<uint8_t>()!=EdgeOverflow::marker) return slot;
    return overflow_.page(index);
}

Range Directory::slots(size_t index,size_t count) const {
    if (!count || index>=blocks_ || count>blocks_-index) throw std::out_of_range("block index");
    size_t a=offset(index),b=offset(index+count);
    if (a<(blocks_+1)*sizeof(uint64_t) || b<a || b>section_.size())
        throw std::runtime_error("invalid block range");
    return section_.slice(a,b-a);
}

// Keep the original directory when lengths match. Otherwise, adjust only
// affected offsets while passing contiguous payload runs straight from mmap.
void Directory::splice(const Replacements& edits,const std::function<void(Bytes)>& emit) const {
    if (edits.empty()) return section_.visit(emit);
    size_t start=(blocks_+1)*sizeof(uint64_t);
    size_t next=0;
    bool resized=false;
    for (const auto& edit:edits) {
        if (edit.index<next) throw std::logic_error("unsorted block edits");
        if (slots(edit.index).size()!=edit.bytes.size()) resized=true;
        next=edit.index+1;
    }
    if (!resized) section_.slice(0,start).visit(emit);
    else {
        // Offset changes may extend to the last entry. Stream the directory
        // in fixed windows, carrying only the next edit and cumulative drift.
        std::array<uint64_t,512> offsets;
        int64_t drift=0;
        auto edit=edits.begin();
        uint64_t prior=0;
        for (size_t first=0;first<=blocks_;) {
            auto n=std::min(offsets.size(),blocks_+1-first);
            section_.slice(first*8,n*8).copy(offsets.data());
            for (size_t j=0;j<n;++j) {
                auto value=offsets[j];
                if (value<prior || value>section_.size()) throw std::runtime_error("invalid block offset");
                if (edit!=edits.end() && first+j==edit->index+1) {
                    drift+=int64_t(edit->bytes.size())-int64_t(value-prior);
                    ++edit;
                }
                prior=value;
                offsets[j]=value+drift;
            }
            emit({reinterpret_cast<const char*>(offsets.data()),n*8});
            first+=n;
        }
    }
    for (const auto& edit:edits) {
        size_t end=offset(edit.index);
        if (end<start) throw std::runtime_error("nonmonotone patch offsets");
        section_.slice(start,end-start).visit(emit);
        emit(edit.bytes);
        start=offset(edit.index+1);
    }
    section_.drop(start).visit(emit);
}

// Stream complete blocks using the exact same encoding as the table writer.
void block(std::string& out,Bytes raw,size_t width,bool padded) {
    size_t start=out.size();
    if (!width || width>64 || width%4 || raw.size()%width || raw.size()>rows*width)
        throw std::invalid_argument("invalid block dimensions");
    auto compact=columns(raw,width);
    auto packed=graph_compress(compact);
    if (raw.size()<=std::min(compact.size(),packed.size())) {
        out.push_back(0);
        out.append(raw);
    } else if (compact.size()<=packed.size()) {
        out.push_back(1);
        out.append(compact);
    } else {
        out.push_back(2);
        out.append(packed);
    }
    // A padded block reserves five bits in the codec tag for 0..31 trailing zeroes.
    // A small change in one compressed block usually leaves later blocks in place.
    if (padded) {
        size_t padding=(32-(out.size()-start)%32)%32;
        out[start]|=char(padding<<2);
        out.append(padding,'\0');
    }
}

namespace {
// Replace a prefix of LZ tokens by single-byte literals until the stream
// fits the target with at most 31 ordinary padding bytes. A shortened copy
// keeps its distance because the decoded prefix is identical byte for byte.
std::string literal_prefix(Bytes input,Bytes tokens,size_t target) {
    std::string result;
    while (!tokens.empty() && result.size()+tokens.size()+31<target) {
        auto tag=read<uint8_t>(tokens);
        bool copy=tag>=128;
        size_t minimum=copy?4:1;
        size_t length=(tag&127)+minimum;
        auto data=take_bytes(tokens,copy?2:length);
        // Even expanding a whole 16-byte copy costs only 29 extra bytes.
        // Leave a legal trailing token if the entire token would overshoot.
        while (length && result.size()+1+data.size()+tokens.size()+31<target) {
            size_t n=length>16 ? 12 : length;
            for (char c:take_bytes(input,n)) {
                result.push_back(0);
                result.push_back(c);
            }
            if (!copy) data.remove_prefix(n);
            length-=n;
        }
        if (length) {
            result.push_back(char((copy?128:0)+length-minimum));
            result.append(data);
        }
    }
    result.append(tokens);
    return result;
}
}

// Input is a full padded page just emitted by block(), never mapped data.
// The CTG reader permits only 0..31 zeroes on a 32-byte page boundary.
// Use legal LZ literals for any extra space at the end of a group, leaving
// raw or incompressible pages in their ordinary representation.
void align_edge(std::string& encoded,size_t prefix,size_t width) {
    size_t extra=edge_reserve(prefix+encoded.size());
    auto tag=uint8_t(encoded.front());
    if (!extra || (tag&3)==0) return;
    auto target=encoded.size()+extra-1; // exclude the mode byte
    Bytes payload(encoded);
    payload.remove_prefix(1);
    payload.remove_suffix(tag>>2);
    std::string compact,tokens;
    if ((tag&3)==1) {
        literals(tokens,payload);
        if (tokens.size()>target) return;
        compact.assign(payload);
    } else {
        expand(payload,rows*(width/sizeof(Word))*5,compact);
        tokens.assign(payload);
    }
    auto result=literal_prefix(compact,tokens,target);
    if (result.size()>target || target-result.size()>31) return;
    encoded.assign(1,char(2|((target-result.size())<<2)));
    encoded.append(result);
    encoded.resize(target+1,'\0');
}

// Compare raw, column deltas and compressed deltas independently for each block.
std::string numbers(Bytes data,size_t width,bool padded) {
    if (!width || width>64 || width%4 || data.size()%width) throw std::invalid_argument("table width");
    size_t chunk=rows*width;
    Writer out((data.size()+chunk-1)/chunk);
    while (!data.empty()) {
        out.mark();
        auto raw=take_bytes(data,std::min(data.size(),chunk));
        block(out.data,raw,width,padded);
    }
    out.mark();
    return std::move(out.data);
}

// Restore one block in row order. Decode exactly the expected number of values.
void decode(Bytes block,size_t count,size_t width,std::span<Word> result,bool padded) {
    if (count>rows || !width || width>64 || width%4 || count*width>result.size_bytes())
        throw std::runtime_error("invalid output size");
    size_t fields=width/4;
    auto mode=read<uint8_t>(block);
    if (padded) {
        size_t padding=mode>>2;
        if (padding>31 || (block.size()+1)%32 || padding>block.size() ||
            block.substr(block.size()-padding).find_first_not_of('\0')!=Bytes::npos)
            throw std::runtime_error("invalid block padding");
        mode&=3;
        block.remove_suffix(padding);
    }
    if (mode==0) {
        if (block.size()!=count*width) throw std::runtime_error("bad raw block");
        std::memcpy(result.data(),block.data(),block.size());
        return;
    }
    std::string expanded;
    if (mode==2) {
        expand(block,count*fields*5,expanded);
        block=expanded;
    } else if (mode!=1) throw std::runtime_error("unknown number codec");
    for (size_t col=0;col<fields;++col) {
        Word prev=0;
        for (size_t i=0;i<count;++i) {
            Word d=integer(block);
            prev+=(d>>1)^(0u-(d&1));
            result[i*fields+col]=prev;
        }
    }
    if (!block.empty()) throw std::runtime_error("trailing number bytes");
}
}

namespace ct::codec {
namespace {
// Front coding compares adjacent names and signatures without sorting or
// changing any logical offsets. Prefix length is measured in bytes, not glyphs.
std::string prefixes(Bytes raw) {
    Bytes previous;
    std::string out;
    while (!raw.empty()) {
        auto length=read<Word>(raw);
        auto current=take_bytes(raw,length);
        size_t same=0;
        while (same<std::min(previous.size(),current.size()) && previous[same]==current[same])
            ++same;
        varint(out,Word(same));
        varint(out,Word(length-same));
        out.append(current.substr(same));
        previous=current;
    }
    return out;
}

// Recreate the original length-prefixed bytes so all table references stay valid.
void restore(Bytes input,std::string& out) {
    size_t previous=0,length=0;
    out.clear();
    out.reserve(2*page);
    while (!input.empty()) {
        size_t same=integer(input),suffix=integer(input);
        if (same>length || out.size()+4+same+suffix>2*page)
            throw std::runtime_error("invalid prefix length");
        length=same+suffix;
        append(out,Word(length));
        size_t start=out.size();
        if (same) out.append(out,previous,same);
        out.append(take_bytes(input,suffix));
        previous=start;
    }
}

// Select the smallest reversible representation of each independent page.
// Huge strings stay mapped rather than extending the decompression budget.
void encode_page(Bytes raw,std::string& output) {
    if (raw.size()>2*page) {
        output.push_back(0);
        output.append(raw);
        return;
    }
    auto lz=graph_compress(raw);
    auto front=prefixes(raw);
    auto both=graph_compress(front);
    const Bytes options[]={raw,lz,front,both};
    size_t best=0;
    for (size_t i=1;i<4;++i) if (options[i].size()<options[best].size()) best=i;
    output.push_back(char(best));
    output.append(options[best]);
}

}

// A front-coded record needs at most two two-byte lengths plus its suffix,
// so its intermediate representation also fits within two logical pages.
void decode_string_page(Bytes block,uint8_t mode,std::string& output) {
    if (mode<1 || mode>3) throw std::runtime_error("invalid string codec");
    if (mode==1) return expand(block,2*page,output);
    std::string scratch;
    if (mode==3) {
        expand(block,2*page,scratch);
        block=scratch;
    }
    restore(block,output);
}

// Group complete length-prefixed strings by the page holding their first byte.
// A long string can straddle several pages, leaving empty directory entries.
// Store such groups verbatim to keep the decoder's scratch space bounded.
std::string strings(Bytes pool) {
    size_t pages=(pool.size()+page-1)/page;
    Writer out(pages);
    size_t pos=0;
    for (size_t p=0;p<pages;++p) {
        out.mark();
        size_t start=pos;
        while (pos<(p+1)*page && pos<pool.size()) {
            auto cursor=pool.substr(pos);
            size_t length=read<Word>(cursor);
            if (length>cursor.size()) throw std::runtime_error("truncated string pool");
            pos+=sizeof(Word)+length;
        }
        if (start==pos) continue;
        auto raw=pool.substr(start,pos-start);
        append(out.data,uint16_t(start-p*page));
        encode_page(raw,out.data);
    }
    out.mark();
    return std::move(out.data);
}

// Store only page descriptors on open. Materialize a compressed page once on first use.
void StringPages::take(Bytes& body,size_t length) {
    Range rest(body);
    take(rest,length);
    body=rest.mapped();
}

void StringPages::take(Range& body,size_t length) {
    length_=length;
    size_t pages=(length+page-1)/page;
    directory_.take(body,pages);
    entries_=std::make_unique<Entry[]>(pages);
}

// The manifest is the final interned string. Keep the leading page shift
// because the previous page can end partway into this logical page.
std::string StringPages::changed_tail(Word offset,Bytes replacement) const {
    if (size_t(offset)+4+replacement.size()!=length_ || text(offset).size()!=replacement.size())
        throw std::runtime_error("manifest is not a fixed-size tail");
    size_t index=offset/page;
    std::string scratch;
    auto data=directory_.range(index).load(scratch,length_+3);
    auto shift=read<uint16_t>(data);
    auto mode=read<uint8_t>(data);
    std::string raw;
    if (mode) decode_string_page(data,mode,raw);
    else raw.assign(data);
    auto start=offset%page-shift+4;
    if (start+replacement.size()!=raw.size()) throw std::runtime_error("bad final page");
    raw.replace(start,replacement.size(),replacement);
    std::string encoded;
    append(encoded,shift);
    encode_page(raw,encoded);
    return encoded;
}

// Preserve string_view lifetime by retaining previously decoded pages. Raw
// strings are returned directly from the mapping, including very long names.
Bytes StringPages::text(Word offset) const {
    if (offset>=length_) throw std::runtime_error("bad string offset");
    size_t index=offset/page;
    auto& entry=entries_[index];
    std::call_once(entry.ready,[&]{
        auto encoded=directory_.range(index);
        auto shift=encoded.field<uint16_t>();
        auto mode=encoded.field<uint8_t>(2);
        encoded=encoded.drop(3);
        if (mode>3 || shift>offset%page) throw std::runtime_error("bad string page");
        entry.shift=shift;
        if (!mode) {
            // Raw pages may contain one string spanning many logical pages.
            entry.view=encoded.load(entry.bytes,length_-index*page-shift);
        } else {
            std::string scratch;
            decode_string_page(encoded.load(scratch,4*page),mode,entry.bytes);
            entry.view=entry.bytes;
        }
    });
    auto block=entry.view;
    size_t local=offset%page,shift=entry.shift;
    if (shift>local) throw std::runtime_error("bad string offset");
    if (block.size()>length_-index*page-shift) throw std::runtime_error("bad string page size");
    take_bytes(block,local-shift);
    auto length=read<Word>(block);
    return take_bytes(block,length);
}
}
