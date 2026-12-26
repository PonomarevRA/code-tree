#pragma once
#include "proof/tokens.hpp"
#include <optional>
#include <unordered_set>

namespace ct::documents::proof {
namespace additive {

// Adapted word and abbreviation tables from Mathlib/Tactic/Translate/ToAdditive.lean
// (leanprover-community/mathlib4, 0df444a360ea). Copyright (c) 2017 Mario Carneiro.
// Authors: Mario Carneiro, Yury Kudryashov, Floris van Doorn, Jon Eugster,
// Bryan Gin-ge Chen, Jovan Gerbscheid. Licensed under Apache-2.0.
// This C++ representation separates translated case units with spaces.
inline const std::unordered_map<View,View> words{
    {"one","Zero"},{"mul","Add"},{"smul","VAdd"},{"inv","Neg"},{"div","Sub"},
    {"sdiv","VSub"},{"prod","Sum"},{"hmul","HAdd"},{"hsmul","HVAdd"},{"hdiv","HSub"},
    {"hpow","HSMul"},{"finprod","Finsum"},{"tprod","TSum"},{"pow","NSMul"},
    {"npow","NSMul"},{"zpow","ZSMul"},{"mabs","Abs"},{"monoid","Add Monoid"},
    {"submonoid","Add Submonoid"},{"group","Add Group"},{"subgroup","Add Subgroup"},
    {"semigroup","Add Semigroup"},{"torsor","Add Torsor"},{"magma","Add Magma"},
    {"haar","Add Haar"},{"prehaar","Add Prehaar"},{"unit","Add Unit"},{"units","Add Units"},
    {"cyclic","Add Cyclic"},{"semigrp","Add Semigrp"},{"grp","Add Grp"},
    {"commute","Add Commute"},{"semiconj","Add Semiconj"},{"conjugates","Add Conjugates"},
    {"conj","Add Conj"},{"commutator","Add Commutator"},{"rootable","Divisible"},
    {"zpowers","ZMultiples"},{"powers","Multiples"},{"multipliable","Summable"},
    {"gpfree","APFree"},{"quantale","Add Quantale"},{"square","Even"},
    {"mconv","Conv"},{"irreducible","Add Irreducible"},{"mlconvolution","LConvolution"}
};
inline const std::unordered_map<View,View> abbreviations{
    {"isCancelAdd","IsCancelAdd"},{"isLeftCancelAdd","IsLeftCancelAdd"},
    {"isRightCancelAdd","IsRightCancelAdd"},{"cancelAdd","AddCancel"},
    {"leftCancelAdd","AddLeftCancel"},{"rightCancelAdd","AddRightCancel"},
    {"cancelCommAdd","AddCancelComm"},{"commAdd","AddComm"},
    {"zero_le","Nonneg"},{"zeroLE","Nonneg"},{"zero_lt","Pos"},{"zeroLT","Pos"},
    {"lezero","Nonpos"},{"le_zero","Nonpos"},{"ltzero","Neg"},{"lt_zero","Neg"},
    {"addAntidiagonal","Antidiagonal"},{"addSingle","Single"},{"addSupport","Support"},
    {"addTSupport","TSupport"},{"addPointed","Pointed"},{"addSpanning","Spanning"},
    {"addIndicator","Indicator"},{"isEven","Even"},{"isRegular","IsAddRegular"},
    {"isLeftRegular","IsAddLeftRegular"},{"isRightRegular","IsAddRightRegular"},
    {"hasFundamentalDomain","HasAddFundamentalDomain"},{"quotientMeasure","AddQuotientMeasure"},
    {"negFun","InvFun"},{"uniqueProds","UniqueSums"},{"orderOf","AddOrderOf"},
    {"zeroLePart","PosPart"},{"leZeroPart","NegPart"},{"isScalarTower","VAddAssocClass"},
    {"isOfFinOrder","IsOfFinAddOrder"},{"isCentralScalar","IsCentralVAdd"},
    {"function_addSemiconj","Function_semiconj"},{"function_addCommute","Function_commute"},
    {"divisionAddMonoid","SubtractionMonoid"},{"subNegZeroAddMonoid","SubNegZeroMonoid"},
    {"modularCharacter","AddModularCharacter"},{"addShift","Shift"},{"addSubshift","Subshift"},
    {"isQuotientCoveringMap","IsAddQuotientCoveringMap"},{"addExact","Exact"},
    {"isMonHom","IsAddMonHom"},{"mapMon","MapAddMon"},{"monObj","AddMonObj"},
    {"isModHom","IsAddModHom"},{"mapMod","MapAddMod"},{"modObj","AddModObj"},
    {"yonedaMon","YonedaAddMon"},{"conGen","AddConGen"},{"unoneD","unzeroD"},{"unone","unzero"}
};

inline bool capital(char c) { return c>='A' && c<='Z'; }

// GuessName.decapitalizeSeq lowers the whole initial acronym, e.g. NSMul → nsmul.
inline void decapitalize(String& word) {
    for (char& c:word) {
        if (!capital(c)) break;
        c+='a'-'A';
    }
}

// Split at underscores, primes and Lean's case boundaries. Keep consecutive
// capitals together except at the special boundaries of GuessName.splitCase.
inline size_t width(View rest) {
    if (rest.front()=='_' || rest.front()=='\'') return 1;
    for (size_t i=1;i<rest.size();++i) {
        if (rest[i]=='_' || rest[i]=='\'') return i;
        if (!capital(rest[i])) continue;
        if (i==2) {
            View pair=rest.substr(0,2);
            if (pair=="LE" || pair=="LT" || pair=="GE" || pair=="GT" || pair=="WF") return i;
        }
        if (i==3 && rest.starts_with("Coe")) {
            if (rest.starts_with("CoeTC")) return 5;
            if (rest.starts_with("CoeT")) return 4;
            if (rest.starts_with("CoeHTCT")) return 7;
        }
        if (!capital(rest[i-1])) return i;
    }
    return rest.size();
}

// Apply word substitutions first. Keep each part for the abbreviation pass.
inline void translate(View part,std::vector<String>& parts) {
    String key(part);
    for (char& c:key) if (capital(c)) c+='a'-'A';
    auto found=words.find(key);
    if (found==words.end()) {
        parts.emplace_back(part);
        return;
    }
    View replacement=found->second;
    size_t space=replacement.find(' ');
    parts.emplace_back(replacement.substr(0,space));
    if (!capital(part.front())) decapitalize(parts.back());
    if (space!=View::npos) parts.emplace_back(replacement.substr(space+1));
}

// Match shortest whole-unit abbreviations after translation, e.g. add + Single
// becomes single. Uppercase fragments cannot abbreviate across an underscore.
inline String guess(View name) {
    std::vector<String> parts;
    while (!name.empty()) {
        size_t n=width(name);
        translate(name.substr(0,n),parts);
        name.remove_prefix(n);
    }
    String result,key;
    for (size_t i=0;i<parts.size();) {
        key.clear();
        bool upper=capital(parts[i].front());
        bool matched=false;
        // Every dictionary key is shorter than 32 bytes. Bound unsuccessful
        // lookahead on long identifiers with many one-letter components.
        for (size_t j=i;j<parts.size() && key.size()+parts[j].size()<=32;++j) {
            if (parts[j]=="'" || (upper && parts[j]=="_")) break;
            key+=parts[j];
            String lookup=key;
            decapitalize(lookup);
            auto hit=abbreviations.find(lookup);
            if (hit==abbreviations.end()) continue;
            String replacement(hit->second);
            if (!upper) decapitalize(replacement);
            result+=replacement;
            i=j+1;
            matched=true;
            break;
        }
        if (!matched) result+=parts[i++];
    }
    return result;
}

// Imported namespace translations depend on the elaborator's environment.
// Skip components with a possible word translation or a recorded local alias.
inline bool stable(View prefix,const std::unordered_set<View>& aliases) {
    while (!prefix.empty()) {
        size_t end=prefix.find('.');
        View component=prefix.substr(0,end);
        if (aliases.contains(component) || guess(component)!=component) return false;
        if (end==View::npos) break;
        prefix.remove_prefix(end+1);
    }
    return true;
}

// Translate.Core.targetName replaces as many trailing path components as the
// explicit target supplies. A leading _root_ disables this depth heuristic.
inline String target(View source,View scope,View provided,const std::unordered_set<View>& aliases) {
    constexpr View root="_root_.";
    if (source.find("«")!=View::npos || scope.find("«")!=View::npos ||
        provided.find("«")!=View::npos) return {};
    String path;
    if (source.starts_with(root)) source.remove_prefix(root.size());
    else path=scope;
    path+=source;
    size_t keep=path.rfind('.')+1;
    String result;
    if (provided.starts_with(root)) result=provided.substr(root.size());
    else {
        for (char c:provided)
            if (c=='.' && keep) keep=keep==1 ? 0 : path.rfind('.',keep-2)+1;
        View prefix=View(path).substr(0,keep);
        if (!stable(prefix,aliases)) return {};
        result=prefix;
        if (provided.empty()) result+=guess(View(path).substr(keep));
        else result+=provided;
    }
    if (result==path || result.size()>1024) return {};
    if (result.starts_with(scope)) return result.substr(scope.size());
    return String(root)+result;
}
}

// Extract the outer translation only. Attributes nested inside (attr := ...)
// run on the generated declaration and cannot supply its explicit name.
class Additive {
    size_t brackets=0;
    Row attribute;
    std::optional<Pos> position;
    View provided;
    String spelling;
    std::unordered_set<View> aliases;
    bool invalid=false,ready=false,waiting=false,custom=false,command=false;

    // A translated declaration may later serve as a namespace. Keep only
    // borrowed leaf names, conservatively skipping same-named prefixes too.
    void remember(View name) {
        aliases.insert(name.substr(name.rfind('.')+1));
    }

    // A completed declaration or standalone command consumes the attribute.
    void clear_request() {
        ready=invalid=false;
        position.reset();
        provided={};
    }

    // Parse one comma-delimited attribute without confusing options or
    // nested tactics with top-level argument names.
    void request(size_t at,size_t end) {
        if (position) { invalid=true; return; }
        position=attribute[at++].pos;
        if (at<end && attribute.text(at)=="?") ++at;
        while (at<end && attribute.text(at)=="(") {
            View key=attribute.text(at+1);
            if ((key!="attr" && key!="reorder" && key!="relevant_arg" && key!="rename" &&
                 key!="dont_translate") || attribute.text(at+2)!=":=" ||
                attribute.text(at+3)==")") {
                invalid=true;
                return;
            }
            size_t depth=1;
            ++at;
            while (at<end && depth) {
                if (attribute.text(at)=="(") ++depth;
                if (attribute.text(at)==")") --depth;
                ++at;
            }
        }
        if (at==end) return;
        provided=attribute.text(at);
        if (at+1!=end || !lean_identifier(provided) || provided=="existing" ||
            provided=="none" || provided=="self") invalid=true;
    }

    // Split a balanced attribute list only at its outer commas.
    void parse() {
        size_t start=0;
        String closing;
        for (size_t i=0;i<=attribute.size();++i) {
            View name=attribute.text(i);
            if (name=="(") closing+=')';
            if (name=="[") closing+=']';
            if (name=="{") closing+='}';
            if (name==")" || name=="]" || name=="}") {
                if (closing.empty() || closing.back()!=name.front()) { invalid=true; return; }
                closing.pop_back();
            }
            if (!closing.empty() || (i<attribute.size() && name!=",")) continue;
            View head=attribute.text(start);
            if (head=="to_additive" || head=="to_additive?") request(start,i);
            start=i+1;
        }
        if (!closing.empty()) invalid=true;
    }

public:
    // Called before modifier removal on each non-empty Lean row. Retain a
    // request across comments, stacked attributes and split declaration heads.
    void observe(const Row& row) {
        if (ready) clear_request();
        if (waiting) { waiting=false; ready=true; return; }
        for (size_t i=0;i<row.size();++i) {
            View name=row.text(i);
            if (brackets) {
                if (name=="[") ++brackets;
                if (name=="]") --brackets;
                if (!brackets) {
                    if (!invalid) parse();
                    attribute.clear();
                    if (command) {
                        // Standalone attributes apply to the identifiers after
                        // the closing bracket, possibly on the following row.
                        command=position.has_value();
                        clear_request();
                        if (!command) return;
                    }
                } else if (attribute.size()<1024) attribute.push_back(row[i]);
                else invalid=true;
                continue;
            }
            if (command) {
                command=false;
                if (lean_identifier(name)) {
                    for (;i<row.size() && lean_identifier(row.text(i)) && row.text(i)!="in";++i)
                        remember(row.text(i));
                    return;
                }
            }
            if ((name=="@" || name=="attribute") && row.text(i+1)=="[") {
                command=name=="attribute";
                ++i;
                brackets=1;
                continue;
            }
            if (name=="public" || name=="private" || name=="protected" || name=="noncomputable" ||
                name=="unsafe" || name=="partial" || name=="meta" || name=="nonrec") continue;
            if (name=="to_additive_name_hint") custom=true;
            if (name=="insert_to_additive_translation") {
                if (lean_identifier(row.text(i+1))) remember(row.text(i+1));
                else custom=true;
            }
            if (!position && !invalid) return;
            // Structures and inductives must already have a translated counterpart.
            if (name!="def" && name!="abbrev" && name!="opaque" && name!="irreducible_def" &&
                name!="theorem" && name!="lemma" && name!="instance") invalid=true;
            waiting=!invalid && i+1==row.size();
            ready=!waiting;
            return;
        }
    }

    // The returned name is borrowed until the next call. The binder owns
    // any copy needed by its persistent local index.
    std::optional<Token> generated(Token original,View scope={}) {
        if (!ready || !position) return {};
        // Even `existing` and structure annotations can redirect a namespace
        // without producing a new declaration here.
        spelling.clear();
        if (!invalid && (!custom || provided.starts_with("_root_.")))
            spelling=additive::target(original.name,scope,provided,aliases);
        remember(original.name);
        if (spelling.empty()) return {};
        return Token{spelling,*position};
    }
};
}
