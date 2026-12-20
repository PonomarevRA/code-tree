#include "languages/sink.hpp"
#include <unordered_set>

namespace ct {
namespace {
// Native symbols remain immutable. Build a separate set of local observations
// and merge only after every callback and coordinate has been validated.
class Extension : private languages::CheckedSink {
    const File& file;
    const Language& language;
    const std::vector<Node>& original;
    Id count;
    std::vector<Node> added;
    Writer links;
    languages::Cursor nodes,sites;
    std::unordered_set<uint64_t> occupied;
    size_t remaining=16u<<20;

    void charge(size_t bytes) {
        if (bytes>remaining) throw symbols::Invalid{};
        remaining-=bytes;
    }
    static uint64_t key(Id line,Id column) { return uint64_t(line)<<32 | column; }
    // Pointers into original stay valid until the extension has returned.
    static int32_t get(void* ctx,Id id,ct_node* result) {
        auto& self=*static_cast<Extension*>(ctx);
        return self.accept([&]{
            if (!result || id>=self.count) throw symbols::Invalid{};
            const auto& n=self.original[id];
            *result={n.line,n.column,0,0,view(n.file),view(n.name),view(n.kind),view(n.signature),view(n.provider)};
        });
    }

    // Never reuse a native location. Node addresses in exported graphs are
    // path, line and column, independent of provider or declaration kind.
    static int32_t add(void* ctx,size_t offset,ct_view name,ct_view kind,Id* result) {
        auto& self=*static_cast<Extension*>(ctx);
        return self.accept([&]{
            if (!result) throw symbols::Invalid{};
            std::string symbol(label(name)),category(label(kind));
            auto pos=self.nodes.at(self.file.text,offset);
            if (self.occupied.empty())
                for (const auto& n:self.original) self.occupied.insert(key(n.line,n.column));
            if (!self.occupied.insert(key(pos.line,pos.column)).second) throw symbols::Invalid{};
            self.charge(384+self.file.path.size()+symbol.size()*2+category.size());
            *result=self.count+Id(self.added.size());
            self.added.push_back({self.file.path,pos.line,pos.column,symbol,"extension:"+category,
                                  self.language.provider+":"+symbol,self.language.provider});
        });
    }

    // Reuse the local-edge encoding also used by structure and test discovery.
    // No plugin declaration or dependency key enters native overload resolution.
    static int32_t link(void* ctx,Id from,Id to,size_t offset,ct_view relation) {
        auto& self=*static_cast<Extension*>(ctx);
        return self.accept([&]{
            if (std::max(from,to)>=self.count+self.added.size()) throw symbols::Invalid{};
            auto pos=self.sites.at(self.file.text,offset);
            auto reason=self.language.provider+":"+std::string(label(relation));
            auto& target=to<self.count?self.original[to]:self.added[to-self.count];
            self.charge(64+reason.size()+target.name.size());
            self.links.number(from);
            self.links.number(to);
            self.links.number(pos.line);
            self.links.number(pos.column);
            self.links.text(target.name);
            self.links.text(reason);
        });
    }
public:
    Extension(const File& source,const Language& plugin,const Facts& facts,bool semantic)
        :file(source),language(plugin),original(facts.nodes),count(Id(original.size())) {
        if (semantic && count && (original.back().kind=="module" || original.back().kind=="project")) --count;
    }

    // Insert before the reserved module anchor. All previous declaration
    // ordinals and all native fact streams remain unchanged.
    void run(Facts& facts) {
        ct_extension_sink sink{this,count,get,add,link};
        int status=language.augment(language.context,view(file.path),view(file.text),&sink);
        if (failed || status!=CT_OK)
            throw std::runtime_error(language.provider+" extension failed for "+file.path);
        facts.nodes.insert(facts.nodes.begin()+count,std::make_move_iterator(added.begin()),
                           std::make_move_iterator(added.end()));
        facts.hardware+=links.data;
    }
};
}

void Language::extend(const File& file,Facts& facts,bool semantic) const {
    Extension(file,*this,facts,semantic).run(facts);
}
}
