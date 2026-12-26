#pragma once
#include "../model.hpp"

namespace ct::trace {
// All coordinates use the graph's one-based UTF-16 convention. Indices below
// are relative to one method. No views into source buffers survive extraction.
inline constexpr Id none=UINT32_MAX;
inline constexpr Id receiverSlot=none-1; // The implicit instance precedes explicit arguments.
struct Pos {
    Id line=0,column=0;
    auto operator<=>(const Pos&) const = default;
};
enum class Kind { parameter, assignment, read, check, literal, result, returned, unknown,
                  member_read, member_write, awaited, lambda, linq, sink };
enum class State { inherit, guarded, nonnull, null_value, unknown };
struct Value {
    Pos pos;
    std::string name;
    Kind kind=Kind::read;
    State state=State::inherit;
    Id width=1;
    Pos guard{}; // Evidence for a dominating check, if any.
    Id input=none,output=none; // First local edge for either traversal.
    Id resultOf=none,argumentOf=none,argument=none;
    bool incomplete=false; // A prior unsupported operation may affect this occurrence.
    std::string path{}; // Member relative to its receiver. Never a global name.
    bool http=false; // Explicit HTTP binding attribute on a parameter.
    bool instanceRead=false; // Read from this instance without an earlier local write.
    bool memberInputs=false,postCallUses=false; // Skip unrelated adjacency scans.
    bool staleMembers=false; // A write may have occurred outside a modelled call.
    bool castProjection=false; // A hidden member or conversion may change nullness.
    Id priorArgument=none; // A preceding call on the unchanged local version.
    Id createdBy=none,receiverOf=none; // Reverse lookup into Method::calls.
};
struct Link {
    Id from,to;
    std::string relation; // e.g. read, assign, check or return
    Id nextInput=none,nextOutput=none;
};
struct Argument {
    Id value=none;
    std::string name{}; // Empty for positional arguments.
    bool byReference=false;
};
struct Invocation {
    Pos pos; // Same method identifier coordinate as the snapshot call site.
    std::vector<Argument> args;
    Id result=none;
    std::string receiver{}; // Dotted receiver of a simple method call.
    Id receiverVersion=none;
    bool conditional=false;
    Id created=none,receiverValue=none; // Constructed object and explicit instance receiver.
};
// A write escaping via the corresponding object parameter at a normal exit.
struct ExitMember { Id parameter,value; };
struct Method {
    Pos pos; // Declaration coordinate, also used to find its graph vertex.
    // Facts never outlive their snapshot. The first cursor resolves this
    // location, subsequent cursors in the same method share its ordinal.
    mutable Id snapshotNode=none;
    std::vector<Value> values;
    std::vector<Link> links;
    std::vector<Id> parameters,returns;
    std::vector<Invocation> calls;
    std::vector<ExitMember> exits;
    Id normalExits=0;
    bool constructor=false;
    bool receiverEscaped=false; // An opaque operation can change this instance.
    std::string owner; // Declaring type of an instance method, within this source file.
    std::vector<Id> reads; // Incoming instance paths, in source order.
    std::vector<Id> initializers,ensures; // Escaping constructor writes and checked parameters.
    bool extension=false;
    bool variadic=false; // The last parameter may contain a packed array.
    std::string arrayType; // Preserve a params array forwarded to the same type.
    bool incomplete=false; // Unsupported control flow may invalidate proof.
};
struct Cursor { Pos pos; Id method,value; };
struct FileFacts {
    Id first=0,count=0; // This file occupies the same range of location ranks and vertices.
    std::vector<Method> methods;
    std::vector<Cursor> points,owners;
    std::vector<Id> receivers; // Methods using incoming instance state or initializing it.

    // Construct once per cached file so cursor queries share the same tables.
    void index();
};
FileFacts extract_cs(const File& file,const std::vector<std::string>& defines,
                     const std::vector<Pos>& resolvedHelpers={});
}
