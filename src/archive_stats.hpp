#pragma once
#include "archive.hpp"
#include "graph/reverse_segments.hpp"
#include "graph/format.hpp"
#include "graph/insertion.hpp"

namespace ct::archive {
// A stats query needs table endpoints and a single string. Keep the same
// boundary checks as Snapshot without borrowing the whole logical graph.
class MetadataReader {
    static constexpr Text graph="graph.ctg";
    static constexpr size_t alignment=graph_format::alignment;
    const ArchiveView& view;
    uint64_t length;
    Header header;

    // Scalar reads may cross a chunk boundary or start at an odd address.
    template<class T> T field(uint64_t offset) const {
        T value;
        view.read(graph,offset,reinterpret_cast<char*>(&value),sizeof(value));
        return value;
    }

    // Bound both directory endpoints before following any relative offsets.
    uint64_t section(uint64_t offset,uint64_t blocks) const {
        auto index=(blocks+1)*sizeof(uint64_t);
        if (offset>length || index>length-offset || field<uint64_t>(offset)!=index)
            throw std::runtime_error("invalid section directory");
        auto end=field<uint64_t>(offset+index-sizeof(uint64_t));
        if (end<index || end>length-offset) throw std::runtime_error("invalid section size");
        return end;
    }

    // Padded and segmented layouts round numeric tables up to a 1 KiB boundary.
    uint64_t skip(uint64_t offset,Id rows) const {
        offset+=section(offset,(uint64_t(rows)+codec::rows-1)/codec::rows);
        if (!graph_format::uses_padding(header.version)) return offset;
        size_t padding=(alignment-offset%alignment)%alignment;
        std::array<char,alignment> bytes;
        view.read(graph,offset,bytes.data(),padding);
        if (Text(bytes.data(),padding).find_first_not_of('\0')!=Text::npos)
            throw std::runtime_error("invalid section padding");
        return offset+padding;
    }

    // Very long raw strings may span many logical pages. Read just the
    // length-prefixed metadata record after validating the enclosing range.
    std::string raw(uint64_t start,uint64_t remaining) const {
        if (remaining<sizeof(Id)) throw std::runtime_error("missing metadata");
        auto n=field<Id>(start);
        if (n>remaining-sizeof(Id)) throw std::runtime_error("truncated metadata");
        std::string result(n,'\0');
        view.read(graph,start+sizeof(Id),result.data(),n);
        return result;
    }

    // A block can begin late when a previous string crosses this page.
    std::string page(uint64_t start,uint64_t size,uint64_t index) const {
        if (size<3) throw std::runtime_error("missing string page");
        auto shift=field<uint16_t>(start);
        auto mode=field<uint8_t>(start+2);
        size_t local=header.metadata%codec::page;
        if (mode>3 || shift>local) throw std::runtime_error("invalid string page");
        local-=shift;
        size_t limit=header.bytes-index*codec::page-shift;
        start+=3;
        size-=3;
        if (!mode) {
            if (size>limit || local>size) throw std::runtime_error("invalid raw string page");
            return raw(start+local,size-local);
        }
        if (size>2*codec::page) throw std::runtime_error("oversized compressed string page");
        std::string encoded(size,'\0'),decoded;
        view.read(graph,start,encoded.data(),size);
        codec::decode_string_page(encoded,mode,decoded);
        if (decoded.size()>limit || local>decoded.size() || decoded.size()-local<sizeof(Id))
            throw std::runtime_error("invalid decoded string page");
        Id n;
        std::memcpy(&n,decoded.data()+local,sizeof(n));
        local+=sizeof(n);
        if (n>decoded.size()-local) throw std::runtime_error("truncated metadata");
        return decoded.substr(local,n);
    }

    // Check sparse directory bounds without reading overflow payloads or
    // allocating buffers from untrusted lengths. Full verify checks the slots.
    void check_tail(uint64_t pos,Id slots) const {
        if (!(header.version & graph_format::redirected)) {
            if (pos!=length) throw std::runtime_error("trailing snapshot bytes");
            return;
        }
        codec::Range::Read read=[&](uint64_t offset,char* dst,size_t count) {
            view.read(graph,offset,dst,count);
        };
        auto body=codec::Range(read,length).drop(pos);
        codec::EdgeOverflow calls,reverse;
        calls.take(body,codec::protected_pages(header.sites),codec::block_limit<Call>);
        reverse.take(body,codec::protected_pages(slots),codec::block_limit<Id>);
        if (!body.empty() || (!calls.size() && !reverse.size()))
            throw std::runtime_error("invalid edge redirect tail");
    }

    // An insertion keeps its current metadata in the bounded tail after
    // the original pool. Read only that range, even for packed snapshots.
    std::string inserted_metadata() const {
        codec::Range::Read read=[&](uint64_t at,char* dst,size_t n){ view.read(graph,at,dst,n); };
        auto body=codec::Range(read,length).drop(sizeof(Header));
        Insertion delta;
        delta.open(body,header);
        return std::string(delta.text(header.metadata));
    }

    // The segmented layout adds a physical reverse-slot count before the reverse table.
    std::string packed() const {
        uint64_t pos=skip(sizeof(Header),header.nodes);
        pos=skip(pos,header.sites);
        Id slots=header.edges;
        if (graph_format::layout(header.version)==graph_format::segmented) {
            slots=field<Id>(pos);
            if (!reverse_segments::valid_size(header.nodes,header.edges,slots))
                throw std::runtime_error("invalid reverse slot count");
            pos+=sizeof(Id);
        }
        pos=skip(pos,slots);
        pos=skip(pos,header.nodes);
        auto pages=(uint64_t(header.bytes)+codec::page-1)/codec::page;
        auto bytes=section(pos,pages);
        check_tail(pos+bytes,slots);
        auto index=header.metadata/codec::page;
        auto first=field<uint64_t>(pos+index*8);
        auto end=field<uint64_t>(pos+(index+1)*8);
        if (first<(pages+1)*8 || first>end || end>bytes)
            throw std::runtime_error("invalid string block");
        return page(pos+first,end-first,index);
    }

public:
    explicit MetadataReader(const ArchiveView& input)
        :view(input),length(view.size(graph)),header(field<Header>(0)) {}

    // The metadata checksum is independent of the full graph checksum.
    // Whole-archive verification remains an explicit operation.
    std::string read() const {
        graph_format::validate(header);
        auto data=header.version==graph_format::inserted?inserted_metadata():packed();
        Id check=2166136261u;
        for (unsigned char c:data) check=(check^c)*16777619u;
        if (check!=header.meta_check) throw std::runtime_error("damaged metadata");
        check_utf8(data);
        return data;
    }
};
}
namespace ct {
inline std::string archive_metadata(const ArchiveView& view) {
    return archive::MetadataReader(view).read();
}
}
