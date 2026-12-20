#pragma once
#include "extra_lexer.hpp"
#include "wire.hpp"
#include <unordered_map>
#include <unordered_set>

namespace ct::objects {
using namespace extra;
constexpr Id missing=UINT32_MAX;
using Names=std::unordered_set<View>;

// The declarations section is indexed once. Access facts only live for the
// duration of binding one file. Local IDs become global IDs at this boundary.
enum Flag : Id {
    type=1, contract=2, field=4, method=8, hidden=16, internal=32, subclass=64,
    shared=128, deferred=256, sealed=512, parent=1024, implements=2048, alias=4096,
    read=8192, write=16384, invoke=32768, exact=65536, super=131072, bare=262144
};

struct Declaration {
    Id flags, id;
    String key, result;
    Id low=0, high=0;

    // A type carries its canonical key. A member carries its owning type's key.
    // A parent uses the child ID and records the location of the base spelling.
    void save(Writer& w) const {
        w.number(flags); w.number(id); w.text(key); w.text(result); w.number(low); w.number(high);
    }
    static Declaration load(Reader& r) {
        return {r.number(),r.number(),String(r.text()),String(r.text()),r.number(),r.number()};
    }
};

struct Receiver {
    String key;
    Id previous=missing, mode=0;
};

// Each access either names a type or consumes the result of an earlier access
// in the same file. Store no expression, token list, parameter value or body.
struct Access {
    Id caller, owner, line, column, flags, arity;
    String name;
    Receiver receiver;
    void save(Writer& w) const {
        w.number(caller); w.number(owner); w.number(line); w.number(column);
        w.number(flags); w.number(arity); w.text(name); w.text(receiver.key);
        w.number(receiver.previous); w.number(receiver.mode);
    }
    static Access load(Reader& r) {
        return {r.number(),r.number(),r.number(),r.number(),r.number(),r.number(),
                String(r.text()),{String(r.text()),r.number(),r.number()}};
    }
};

// A physical token coordinate is unique in the lexer's one-file view.
inline uint64_t location(Id line,Id column) { return (uint64_t(line)<<32)|column; }
}
