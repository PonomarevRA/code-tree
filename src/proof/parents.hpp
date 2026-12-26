#pragma once
#include "proof/tokens.hpp"
#include <unordered_set>

namespace ct::documents::proof {

// Follow a Lean structure's signature through its direct parents only.
// The scanner retains ownership of ordinary type uses and member declarations.
class Parents {
    String structure;
    Id owner=missing,indent=0;
    bool visible=false,extends=false;
    size_t boundary=0;
    std::unordered_set<String> aliases;
    std::unordered_set<View> seen;
    std::vector<View> closing;
    Row parent;

    // Nested arguments, including universe lists and named parameters,
    // cannot separate parents or introduce a projection name.
    static View close(View token) {
        if (token=="(") return ")";
        if (token=="[") return "]";
        if (token=="{") return "}";
        if (token=="⦃") return "⦄";
        if (token=="⟨") return "⟩";
        return {};
    }

    // Quoted components can themselves contain dots. Do not split those
    // paths, or guess an identifier from a Lean expression or command.
    static bool plain(View name) {
        return lean_identifier(name) && name.find("«")==View::npos &&
               name!="by" && name!="if" && name!="let" && name!="fun" &&
               name!="match" && name!="show" && name!="extends" &&
               name!="Type" && name!="Prop" && name!="Sort";
    }

    // Lean.Elab.Structure uses an explicit atomic name if supplied,
    // otherwise "to" followed by the last component of the structure head.
    // Support direct applications only. Operators can change that head.
    template<class Publish>
    void projection(Publish publish) {
        bool named=parent.text(1)==":";
        if (named && (!plain(parent.text(0)) || parent.text(0).find('.')!=View::npos)) return;
        size_t head=named ? 2 : 0;
        if (parent.text(head)=="@") ++head;
        View type=parent.text(head);
        if (!plain(type)) return;
        for (size_t i=head+1;i<parent.size();++i) {
            View arg=parent.text(i);
            if (arg=="." && parent.text(i+1)=="{") continue;
            if (close(arg).empty() && !lean_identifier(arg) && arg!="_") return;
        }
        if (type.starts_with("_root_.")) type.remove_prefix(7);
        View base=type.substr(type.rfind('.')+1);
        if (type==structure || (type==base && structure.ends_with("."+String(base)))) return;
        if (!seen.insert(type).second) return;
        if (!named && aliases.contains(String(base))) return;
        String name=structure+".";
        if (named) name.append(parent.front().name);
        else name.append("to").append(base);
        if (name.size()<=1024) publish(Token{name,parent[named ? 0 : head].pos},owner,visible);
    }

    // Record just the top-level syntax of the active parent. Borrowed
    // identifier views remain valid across rows of the same source file.
    template<class Publish>
    void scan(const Row& row,size_t at,Publish publish) {
        boundary=row.size();
        for (;at<row.size();++at) {
            View token=row.text(at);
            View end=close(token);
            if (!closing.empty()) {
                if (token==closing.back()) closing.pop_back();
                else if (!end.empty()) closing.push_back(end);
                continue;
            }
            if (token=="where" || token==":=" || token=="deriving") {
                if (token!="deriving") boundary=at;
                finish(publish);
                return;
            }
            if (!end.empty()) closing.push_back(end);
            if (!extends) {
                if (token=="extends") extends=true;
                continue;
            }
            if (token==",") {
                projection(publish);
                parent.clear();
            } else parent.push_back(row[at]);
            // Unsupported or malformed headers must not grow across a file.
            if (parent.size()>1024 || seen.size()>128) { owner=missing; return; }
        }
    }

public:
    // Locally known abbreviations may reduce to a different structure head.
    void alias(View name) { aliases.emplace(name.substr(name.rfind('.')+1)); }

    // First body delimiter or the row length, so inline fields are still visited.
    size_t body() const { return boundary; }

    // A lone head may become a projection label on the next line.
    bool pending_label() const {
        return owner!=missing && extends && parent.size()==1 && plain(parent.front().name);
    }

    // Capture the qualified declaration name before entering its field scope.
    template<class Publish>
    void begin(const Row& row,size_t at,Token original,Id id,bool exported,Publish publish) {
        structure=original.name;
        owner=id;
        indent=row.front().pos.column;
        visible=exported;
        extends=false;
        closing.clear();
        seen.clear();
        parent.clear();
        scan(row,at,publish);
    }

    // A fieldless declaration can end without 'where'. Delay its final
    // projection until a following command rules out another argument or ':'.
    template<class Publish>
    bool continuation(const Row& row,Publish publish) {
        if (owner==missing) return false;
        View first=row.text(0);
        bool keyword=first=="extends" || first=="where" || first==":=";
        if (first=="deriving" || (!keyword && row.front().pos.column<=indent)) {
            finish(publish);
            return false;
        }
        scan(row,0,publish);
        // Only take over rows belonging to an actual parent list. A
        // signature on its own must keep the existing binding behavior.
        return extends;
    }

    // EOF and the first body token both terminate a complete parent list.
    template<class Publish>
    void finish(Publish publish) {
        if (owner!=missing && extends && closing.empty()) projection(publish);
        owner=missing;
    }
};
}
