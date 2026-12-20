#include "grammar_hints.hpp"
#include "languages/sink.hpp"

namespace ct {
namespace {
// Only simple, nonempty names can become suffixes or binding namespaces.
bool identifier(Text name) {
    return !name.empty() && name.size()<=64 &&
        name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_+-")==Text::npos;
}

// Keep coordinates and the first failed sink operation inside one file.
// A plugin that ignores an error cannot publish a partial result.
class Sink : private languages::CheckedSink {
    Text text;
    std::string prefix;
    symbols::Output output;
    languages::Cursor declarations,calls,links;
    Id count=0;

    // Preserve the local ID returned by the sink. A repeated location would
    // alias another declaration, so reject it before defining a second key.
    static int32_t declare_node(void* ctx,size_t offset,ct_view name,ct_view kind,Id arity,Id* id) {
        auto& self=*static_cast<Sink*>(ctx);
        return self.accept([&]{
            if (!id || arity>65535) throw symbols::Invalid{};
            auto symbol=label(name),category=label(kind);
            if (!identifier(category)) throw symbols::Invalid{};
            auto pos=self.declarations.at(self.text,offset);
            auto key=self.prefix+std::string(symbol);
            auto signature=std::string(symbol)+"("+std::to_string(arity)+")";
            auto local=self.output.node(pos,symbol,category,signature);
            if (local!=self.count) throw symbols::Invalid{};
            self.output.define(local,key,arity);
            *id=self.count++;
        });
    }

    // Target names resolve after the stream ends, including forward calls.
    static int32_t call(void* ctx,Id source,size_t offset,ct_view name,Id arity) {
        auto& self=*static_cast<Sink*>(ctx);
        return self.accept([&]{
            if (source>=self.count || arity>65535) throw symbols::Invalid{};
            auto symbol=label(name);
            auto pos=self.calls.at(self.text,offset);
            self.output.use(source,pos,symbol,self.prefix+std::string(symbol),arity);
        });
    }
    // Message fields can repeat. Their local IDs, not names or arities,
    // identify the containing structure and the exact occurrence.
    static int32_t link(void* ctx,Id source,Id target,size_t offset,ct_view relation) {
        auto& self=*static_cast<Sink*>(ctx);
        return self.accept([&]{
            auto name=label(relation);
            if (!identifier(name)) throw symbols::Invalid{};
            auto pos=self.links.at(self.text,offset);
            self.output.local_link(source,target,pos,self.prefix+std::string(name));
        });
    }
public:
    Sink(const File& file,const std::string& provider)
        :text(file.text),prefix(provider+":"),output(file,provider) {}

    // Successful empty results are authoritative. An error cancels publication.
    Facts run(const Language& language,const std::string& path) {
        ct_language_sink api{this,declare_node,call,language.v2?link:nullptr};
        auto result=language.parse(language.context,{path.data(),path.size()},{text.data(),text.size()},&api);
        if (failed || result!=CT_OK)
            throw std::runtime_error(language.provider+" parser failed for "+path);
        return output.finish();
    }
};
}

Facts Language::scan(const File& file) const {
    if (hints) return guided_scan(file,*hints);
    return Sink(file,provider).run(*this,file.path);
}

// No shadowing of built-ins. One parser may own several suffixes under the
// same identity and revision, making their symbols visible to one another.
void Languages::add(const ct_language& item) {
    constexpr uint32_t flags=CT_LANGUAGE_V2|CT_LANGUAGE_NO_DOCS;
    bool v2=item.size & CT_LANGUAGE_V2;
    bool privateInput=item.size & CT_LANGUAGE_NO_DOCS;
    if ((item.size & ~flags)!=sizeof(ct_language) || (privateInput && !v2) || (v2 && !item.parse) ||
        !item.id || !item.extension || !item.revision ||
        bool(item.parse)==bool(item.augment) || size>=128 || !identifier(item.id))
        throw std::invalid_argument("invalid language descriptor");
    Text ext=item.extension;
    if (!ext.starts_with('.') || !identifier(ext.substr(1)))
        throw std::invalid_argument("invalid language extension");
    bool builtin=!provider("file"+std::string(ext)).empty();
    if (builtin!=bool(item.augment) || ext==".blend")
        throw std::invalid_argument("use parse for new text languages or augment for built-in text languages");
    auto name=std::string("user-")+item.id;
    for (const auto& [suffix,group]:entries) {
        for (const auto& entry:group) {
            if (entry.provider==name && entry.revision!=item.revision)
                throw std::invalid_argument("conflicting language revisions");
            if (suffix==ext && (item.parse || entry.provider==name))
                throw std::invalid_argument("duplicate language extension");
        }
    }
    auto& group=entries[std::string(ext)];
    auto position=std::lower_bound(group.begin(),group.end(),name,
        [](const Language& entry,const std::string& key){ return entry.provider<key; });
    group.insert(position,Language{name,item.revision,item.parse,item.augment,item.context,v2,privateInput});
    ++size;
}

// Explicit opt-in only. Do not replace native providers or a registered parser.
void Languages::guide(Text suffix,const File& source) {
    if (!suffix.starts_with('.') || !identifier(suffix.substr(1)) || size>=128 ||
        entries.contains(suffix) || !provider("file"+std::string(suffix)).empty())
        throw std::invalid_argument("grammar needs an unused suffix");
    check_utf8(source.text);
    auto hints=std::make_shared<GrammarHints>(grammar_hints(source));
    Language entry{"native-inferred",1,nullptr,nullptr,nullptr};
    entry.hints=std::move(hints);
    entries[std::string(suffix)].push_back(std::move(entry));
    ++size;
}

const Language* Languages::lookup(Text path) const {
    auto dot=path.rfind('.');
    if (dot==Text::npos) return nullptr;
    auto found=entries.find(path.substr(dot));
    // Some built-in readers recognize a whole filename rather than a suffix.
    if (found==entries.end()) return nullptr;
    const auto& first=found->second.front();
    if (first.primary() && !provider(path).empty()) return nullptr;
    return &first;
}

// All augmenters run after native extraction in stable provider order.
void Languages::extend(const File& file,Facts& facts,bool semantic) const {
    auto dot=file.path.rfind('.');
    if (dot==Text::npos) return;
    auto found=entries.find(Text(file.path).substr(dot));
    if (found==entries.end()) return;
    for (const auto& entry:found->second)
        if (entry.augment) entry.extend(file,facts,semantic);
}

// Sorted, path-independent contract. Never persist executable paths or pointers.
std::string Languages::manifest() const {
    std::string value;
    for (const auto& [suffix,group]:entries) {
        for (const auto& language:group) {
            if (language.hints) {
                value+=suffix+":grammar:"+language.hints->json()+"\n";
                continue;
            }
            const char* mode=language.parse?":parse:":":augment:";
            if (language.v2) mode=language.noDocs?":parse2-private:":":parse2:";
            value+=suffix+mode+language.provider+":"+std::to_string(language.revision)+"\n";
        }
    }
    return value;
}
}
