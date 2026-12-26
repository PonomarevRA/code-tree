#pragma once
#include "proof/tokens.hpp"

namespace ct::documents::proof {

// Recover names from Lean.Elab.Tactic.Ext without running the elaborator.
class Extensional {
    Row attributes;
    size_t brackets=0;
    Token marker{},ext{},second{};
    bool invalid=false,iff=true,flat=true,split=false,ready=false;

    // A previous command cannot lend its attribute to a later declaration.
    void reset() {
        ext={};
        invalid=split=ready=false;
        iff=flat=true;
    }

    // Init.Ext recognizes the two disabling options in this order only.
    bool option(size_t& i,size_t end,View name) const {
        if (i+5>end || attributes.text(i)!="(" || attributes.text(i+1)!=name ||
            attributes.text(i+2)!=":=" || attributes.text(i+3)!="false" ||
            attributes.text(i+4)!=")") return false;
        i+=5;
        return true;
    }

    // Accept literal priorities and the standard named priorities only.
    void request(size_t i,size_t end) {
        if (!ext.name.empty()) { invalid=true; return; }
        ext=attributes[i++];
        second=marker;
        iff=!option(i,end,"iff");
        flat=!option(i,end,"flat");
        if (i==end) return;
        auto priority=attributes.text(i);
        bool numeric=priority.find_first_not_of("0123456789")==View::npos;
        if (i+1!=end || (!numeric && priority!="high" && priority!="low" &&
                         priority!="default")) invalid=true;
    }

    // Only comma-separated attributes at the outer level apply to this
    // declaration. In particular, "grind ext" and "(attr := ext)" do not.
    void parse() {
        std::vector<View> closing;
        size_t start=0;
        for (size_t i=0;i<=attributes.size();++i) {
            auto name=attributes.text(i);
            if (name=="(") closing.push_back(")");
            else if (name=="[") closing.push_back("]");
            else if (name=="{") closing.push_back("}");
            else if (name=="⟨") closing.push_back("⟩");
            else if (name==")" || name=="]" || name=="}" || name=="⟩") {
                if (closing.empty() || name!=closing.back()) { invalid=true; return; }
                closing.pop_back();
            }
            if (!closing.empty() || (i<attributes.size() && name!=",")) continue;
            if (attributes.text(start)=="ext") request(start,i);
            start=i+1;
        }
        if (!closing.empty()) invalid=true;
    }

public:
    // Observe modifiers before the scanner removes them. Keep the request
    // across a split attribute, declaration keyword or name, never a body.
    void observe(const Row& row) {
        if (ready) reset();
        if (split) { ready=true; return; }
        for (size_t i=0;i<row.size();++i) {
            auto name=row.text(i);
            if (brackets) {
                if (name=="[") ++brackets;
                if (name=="]") --brackets;
                if (!brackets) {
                    if (!invalid) parse();
                    attributes.clear();
                } else if (attributes.size()<1024) attributes.push_back(row[i]);
                else invalid=true;
                continue;
            }
            if (name=="@" && row.text(i+1)=="[") {
                marker=row[i++];
                brackets=1;
                continue;
            }
            if (ext.name.empty() && !invalid) return;
            if (name=="private" || name=="protected" || name=="public" || name=="meta" ||
                name=="noncomputable" || name=="unsafe" || name=="nonrec") continue;
            if (name!="structure" && name!="class" && name!="theorem" && name!="lemma") {
                reset();
                return;
            }
            split=i+1==row.size();
            ready=!split;
            return;
        }
    }

    // A structure gets two distinct anchor tokens in the same attribute.
    // A theorem keeps its original spelling and gets only the _iff suffix.
    // The callback must copy borrowed spellings before returning.
    template<class Publish>
    void generated(Token token,View kind,Publish publish) const {
        if (!ready || invalid || ext.name.empty() || token.name.find("«")!=View::npos) return;
        bool structure=kind=="structure" || kind=="class";
        if (!structure && (kind!="theorem" || !flat)) return;
        String name(token.name);
        if (structure) {
            name+=".ext";
            if (name.size()>1024) return;
            publish(Token{name,ext.pos});
        }
        if (iff && name.size()+4<=1024) {
            name+="_iff";
            publish(Token{name,structure ? second.pos : ext.pos});
        }
    }

    // Init/Ext.lean marks these structures from Init/Prelude and Init/Core.
    // Other commands can mix theorems and structures. Each target owns one
    // token, so only emit .ext here and leave the secondary _iff unresolved.
    template<class Publish>
    void command(const Row& row,size_t at,View module,Publish publish) const {
        if (module!="Init.Ext" || at!=0 || row.size()<5 || row.size()>8 ||
            row.text(0)!="attribute" || row.text(1)!="[" || row.text(2)!="ext" ||
            row.text(3)!="]") return;
        // Reject the entire command if any item is unknown or repeated.
        for (size_t i=4;i<row.size();++i) {
            auto type=row.text(i);
            if (type!="Prod" && type!="PProd" && type!="Sigma" && type!="PSigma") return;
            for (size_t j=4;j<i;++j) if (row.text(j)==type) return;
        }
        for (size_t i=4;i<row.size();++i) {
            String name=String(row.text(i))+".ext";
            publish(row[at],Token{name,row[i].pos});
        }
    }
};
}
