#pragma once
#include "extra_lexer.hpp"
#include "wire.hpp"
#include <unordered_set>

namespace ct::extra {
// Only simple using directives and using declarations. A declaration expires
// at the end of the containing brace, even inside a nested statement block.
class CppImports {
    struct Entry {
        Index end;
        View name;
        String path;
        String scope;
    };
    std::vector<Entry> entries;
public:
    // Keep the enclosing namespaces for relative names such as storage in
    // ct::pipeline. Aliases, templates and dependent types stay unsupported.
    void observe(const std::vector<Token>& tokens,Index i,Index end,View scope) {
        while (!entries.empty() && entries.back().end<=i) entries.pop_back();
        if (tokens[i].text!="using" || i+1>=end) return;
        auto j=i+1;
        bool wildcard=tokens[j].text=="namespace";
        if (wildcard) ++j;
        if (j<end && tokens[j].text=="::") {
            ++j;
            scope={};
        }
        String path;
        while (j+1<end && j-i<128) {
            auto& name=tokens[j];
            if (name.literal || name.text.empty() || !initial(name.text.front())) return;
            auto next=tokens[j+1].text;
            if (next==";") {
                if (wildcard) path+=String(name.text)+".";
                if (path.empty()) return;
                if (entries.size()>=64 || path.size()>4096) throw Invalid{};
                entries.push_back({end,wildcard?View{}:name.text,std::move(path),String(scope)});
                return;
            }
            if (next!="::" || path.size()>4096) return;
            path+=String(name.text)+".";
            j+=2;
        }
    }

    // Record each lookup spelling for incremental invalidation. Keep a
    // separate ordered group per directive so nearer namespaces shadow outer
    // ones and two different successful imports remain ambiguous.
    void append(String& key,View name,std::unordered_set<String>& dependencies,size_t& budget) const {
        Writer out;
        for (auto& entry:entries) {
            if (!entry.name.empty() && entry.name!=name) continue;
            if (out.data.empty()) {
                out.data="cpp:using:";
                out.text(key);
            }
            View scope=entry.scope;
            for (;;) {
                size_t cost=scope.size()+entry.path.size()+name.size()+20;
                if (cost>budget) throw Invalid{};
                budget-=cost;
                auto imported="cpp:member:"+String(scope)+entry.path+String(name);
                dependencies.insert(imported);
                out.text(imported);
                if (scope.empty()) break;
                scope.remove_suffix(1);
                auto parent=scope.rfind('.');
                scope=parent==View::npos ? View{} : scope.substr(0,parent+1);
            }
            out.text({});
        }
        if (!out.data.empty()) key=std::move(out.data);
    }
};
}
