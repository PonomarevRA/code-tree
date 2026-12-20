#pragma once
#include "snapshot.hpp"
#include <charconv>
#include <fstream>
#include <set>

namespace ct::solc {
// Views borrow a single bounded document. Decode escapes in place so large
// source and bytecode strings never need a second owning representation.
struct Value {
    Text key,text;
    char kind=0;
    std::vector<Value> items;

    const Value& operator[](Text field) const {
        static const Value absent;
        if (kind=='{') for (const auto& v:items) if (v.key==field) return v;
        return absent;
    }
    Text str(Text field) const {
        const auto& v=(*this)[field];
        return v.kind=='"'?v.text:Text{};
    }
    // Compiler builtins may have negative or reserved reference IDs.
    Id number(Id fallback=unknown) const {
        if (kind!='n') return fallback;
        Id n;
        auto end=text.data()+text.size();
        auto r=std::from_chars(text.data(),end,n);
        return r.ec==std::errc{} && r.ptr==end?n:fallback;
    }
};

class Document {
    std::string bytes;
    size_t pos=0,remaining=4u<<20;
    [[noreturn]] static void invalid() { throw std::invalid_argument("invalid or oversized compiler JSON"); }
    char peek() const { return pos<bytes.size()?bytes[pos]:0; }
    bool take(char c) { if (peek()!=c) return false; ++pos; return true; }
    void space() { while (peek()==' ' || peek()=='\n' || peek()=='\r' || peek()=='\t') ++pos; }

    // Decode UTF-16 escapes, including surrogate pairs, to source UTF-8.
    unsigned unit() {
        if (bytes.size()-pos<4) invalid();
        unsigned n=0;
        for (unsigned i=0;i<4;++i) {
            char c=bytes[pos++];
            n*=16;
            if (c>='0' && c<='9') n+=c-'0';
            else if (c>='a' && c<='f') n+=c-'a'+10;
            else if (c>='A' && c<='F') n+=c-'A'+10;
            else invalid();
        }
        return n;
    }
    void unicode(size_t& dst) {
        unsigned n=unit();
        if (n>=0xd800 && n<0xe000) {
            if (n>=0xdc00 || !take('\\') || !take('u')) invalid();
            unsigned low=unit();
            if (low<0xdc00 || low>=0xe000) invalid();
            n=65536+((n-0xd800)<<10)+low-0xdc00;
        }
        if (n<128) { bytes[dst++]=char(n); return; }
        int count=n<2048?1:n<65536?2:3;
        bytes[dst++]=char((count==1?0xc0:count==2?0xe0:0xf0)|(n>>(6*count)));
        while (count) bytes[dst++]=char(128|((n>>(6*--count))&63));
    }
    Text string() {
        if (!take('"')) invalid();
        size_t start=pos,dst=start;
        while (!take('"')) {
            if (static_cast<unsigned char>(peek())<32) invalid();
            if (!take('\\')) { bytes[dst++]=bytes[pos++]; continue; }
            if (take('u')) { unicode(dst); continue; }
            size_t i=Text("\"\\/bfnrt").find(peek());
            if (i==Text::npos) invalid();
            bytes[dst++]="\"\\/\b\f\n\r\t"[i];
            ++pos;
        }
        return Text(bytes).substr(start,dst-start);
    }
    void digits() {
        size_t start=pos;
        while (peek()>='0' && peek()<='9') ++pos;
        if (pos==start) invalid();
    }
    // Parse full JSON primitives even for ignored compiler settings.
    void scalar(Value& v) {
        size_t start=pos;
        for (Text literal:{"null","true","false"}) {
            if (Text(bytes).substr(pos).starts_with(literal)) {
                pos+=literal.size();
                v.kind='b';
                v.text=literal;
                return;
            }
        }
        take('-');
        if (!take('0')) digits();
        if (take('.')) digits();
        if (take('E') || take('e')) {
            if (!take('-')) take('+');
            digits();
        }
        v.kind='n';
        v.text=Text(bytes).substr(start,pos-start);
    }
    // Bound nesting, total values and key size. Duplicate object keys would
    // make the compiler's source and ID maps ambiguous.
    void parse(Value& v,unsigned depth) {
        if (depth>384 || !remaining--) invalid();
        space();
        v.kind=peek();
        if (v.kind=='"') { v.text=string(); return; }
        if (v.kind!='{' && v.kind!='[') { scalar(v); return; }
        ++pos;
        char end=v.kind=='{'?'}':']';
        space();
        if (take(end)) return;
        std::set<Text> keys;
        do {
            space();
            auto& item=v.items.emplace_back();
            if (v.kind=='{') {
                item.key=string();
                if (item.key.size()>4096 || !keys.insert(item.key).second) invalid();
                space();
                if (!take(':')) invalid();
            }
            parse(item,depth+1);
            space();
        } while (take(','));
        if (!take(end)) invalid();
    }
public:
    Value root;
    // ABI files arrive as validated text through the regular file stream.
    // Own the scratch copy for escape decoding and limit the number of values.
    explicit Document(const File& input):bytes(input.text) {
        remaining=256u<<10;
        parse(root,0);
        space();
        if (pos!=bytes.size() || (root.kind!='{' && root.kind!='[')) invalid();
    }
    // A decoded string keeps its starting byte offset in the original text.
    size_t offset(Text decoded) const { return size_t(decoded.data()-bytes.data()); }

    explicit Document(const fs::path& path) {
        std::ifstream file(path,std::ios::binary|std::ios::ate);
        auto n=file.tellg();
        if (n<=0 || n>(256<<20)) invalid();
        bytes.resize(size_t(n));
        if (!file.seekg(0).read(bytes.data(),n)) invalid();
        check_utf8(bytes);
        // solcjs sometimes prefixes its result with an SMT diagnostic.
        if (bytes.starts_with(">>> ")) {
            auto nl=bytes.find('\n');
            if (nl==Text::npos) invalid();
            pos=nl+1;
        }
        parse(root,0);
        space();
        if (pos!=bytes.size() || root.kind!='{') invalid();
    }
    Document(const Document&)=delete;
    Document& operator=(const Document&)=delete;
};
}
