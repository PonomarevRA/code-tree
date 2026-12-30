#pragma once
#include "csharp_catalog.hpp"
#include "csharp_delta.hpp"
#include "csharp_providers.hpp"
#include "typed_delta.hpp"

namespace ct::storage::resolution {
namespace csharp_delta {
// The inserted member cannot affect other calls unless they mention its
// name. Local functions need block and parent identities beyond Surface.
inline bool unchanged_members(const Facts& before,const Facts& after,const typed_delta::Edit& edit) {
    if (before.declarations.empty() || after.declarations.empty() ||
        before.errors || !before.objects.empty() || !before.modules.empty() ||
        !before.hardware.empty() || !after.objects.empty() ||
        !after.modules.empty() || !after.hardware.empty()) return false;
    Surface a(before.declarations),b(after.declarations);
    if (!a.locals.empty() || !b.locals.empty() || a.header!=b.header || a.context!=b.context)
        return false;
    if (edit.removed!=unknown && !a.methods.erase(edit.oldName)) return false;
    if (edit.added!=unknown && !b.methods.erase(edit.newName)) return false;
    return a.methods==b.methods;
}

// Compare the same C# wire records as cs_queries, including blocked calls,
// named arguments and overload inputs. A caller may move as a whole. Keep
// only the new method's raw references for the ordinary demand resolver.
inline bool split(const Facts& file,const typed_delta::Edit& edit,Id skip,
                  Writer& retained,Writer& changed) {
    Reader input{file.references};
    if (input.empty()) return false;
    for (Id n=input.number();n;--n) input.text();
    changed.data=file.references.substr(0,file.references.size()-input.data.size());
    retained.data=changed.data;
    while (!input.empty()) {
        auto row=input.data;
        auto caller=input.number(),line=input.number();
        auto payload=input.data;
        input.number(); // column
        auto name=input.text();
        if (input.number()!=Id(cs::Lookup::blocked)) {
            input.text();
            for (Id n=input.number();n;--n) {
                input.text();
                input.text();
            }
        }
        if (caller==skip) {
            changed.data.append(row.substr(0,row.size()-input.data.size()));
            continue;
        }
        if (edit.matches(name) || line<file.nodes.at(caller).line) return false;
        retained.number(caller>skip?caller-1:caller);
        retained.number(line-file.nodes[caller].line);
        retained.data.append(payload.substr(0,payload.size()-input.data.size()));
    }
    return true;
}
}

// Use a filtered caller only for a verified single-file structural edit.
// Any failed comparison, or an incomplete catalog, retries the unsliced pass.
template<class Translate>
Bound bind_csharp_member(const Files& files,const Files::value_type& changed,Spool& spool,
                         const Snapshot& previous,Activity& stats,Translate translate) {
    auto& [path,unit]=changed;
    auto before=unpack(path,spool.load(unit.priorFacts));
    auto after=unpack(path,spool.load(unit.slice));
    typed_delta::Edit edit;
    if (before.nodes.size()==after.nodes.size() || !edit.identify(before.nodes,after.nodes) ||
        !csharp_delta::unchanged_members(before,after,edit)) return {};
    Writer oldRows,newRows,removed,inserted;
    if (!csharp_delta::split(before,edit,edit.removed,oldRows,removed) ||
        !csharp_delta::split(after,edit,edit.added,newRows,inserted) ||
        oldRows.data!=newRows.data) return {};
    // Both buffers contain the import header. Equal sizes mean the deleted
    // method owned all old calls and there is nothing to restore.
    if (before.references.size()==removed.data.size()) return {};
    after.references=std::move(inserted.data);
    auto keep=requested_methods(files,spool,previous,stats,&after);
    CSharpCatalog catalog(spool,previous,stats,keep);
    auto result=catalog.bind(files,&after);
    if (result.empty()) return {};
    auto retained=[](Id,const Node& node) {
        return node.kind=="method" || node.kind=="constructor";
    };
    stats.reusedMethods+=typed_delta::restore(previous,unit.old,edit,after.nodes,result.at(path),translate,retained);
    return result;
}
}
