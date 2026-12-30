#pragma once
#include "../stream.hpp"

namespace ct {
// The physical graph remains a regular segmented snapshot. A bounded tail
// inserts one method and its calls in logical order without moving any page.
// New reverse lists replace only the targets of those calls.
struct Insertion {
    struct Point { Id line,column; };
    struct Redirect { Id target,offset,count; };
    struct Footer {
        Header base;
        Id first,nodes,firstSite,sites,added,targetCount,incomingCount;
        Vertex method;
    };
    static constexpr size_t limit=4u<<20;
    static_assert(sizeof(Footer)==108);
    Footer info{};
    size_t baseSize=0;
    std::vector<Point> positions,coordinates;
    std::vector<Id> sorted,incoming;
    std::vector<Call> calls;
    std::vector<Redirect> targets;
    std::string pool;

    // Split off the tail before the normal directory decoder sees the base.
    void open(codec::Range& body,const Header& current);
    void validate_slots(Id slots) const;
    Text text(Id offset) const;
    Vertex node(const Table<Vertex>& table,Id id) const;
    Call call(const Table<Call>& table,Id id) const;
    Id location(const Table<Id>& table,Id rank) const;
    Id reverse(const Table<Id>& table,Id slots,Id offset) const;
    Id move_node(Id id) const { return id==unknown || id<info.added?id:id+1; }
    Id move_site(Id id) const { return id<info.method.first?id:id+info.method.count; }

    // Serialize the edited coordinates and the new rows only. Any change
    // in an existing edge, identity or file order requires normal publication.
    bool prepare(const Snapshot& base,Id first,const Graph& file);
    static bool publish(const Snapshot& base,Id first,const Graph& file,const fs::path& folder,
                        const fs::path& previous,const Metadata& meta,WriteStats& result);
private:
    bool matches_base(const Snapshot& graph,Id first,const Graph& file) const;
    bool write(const Snapshot& base,const fs::path& folder,const fs::path& previous,
               const Metadata& meta,WriteStats& result);
};
}
