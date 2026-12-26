#pragma once
#include "scientific_scope.hpp"

namespace ct::documents::tex_syntax {
using Words=std::unordered_set<View>;

// Commands with a comma-separated list of literal citation keys.
inline bool citation(View cmd) {
    static const Words names{
        "cite","citep","citet","citealp","citealt","citeauthor","citeyear","citeyearpar",
        "Cite","Citep","Citet","Citeauthor","parencite","textcite","autocite","notecite",
        "Parencite","Textcite","Autocite","nocite","footcite","footfullcite","fullcite",
        "footcitetext","smartcite","supercite","citetitle","citedate","citeurl",
        "citeNP","citeA","citeN","citeonline","citeasnoun","shortcite","longcite"
    };
    return names.contains(cmd);
}

// Keep \uses (Lean blueprint) in the label namespace. It declares an
// explicit mathematical dependency but says nothing about proof validity.
inline bool reference(View cmd) {
    static const Words names{
        "ref","pageref","eqref","autoref","Autoref","nameref","Nameref",
        "cref","Cref","cpageref","Cpageref","vref","Vref","vpageref","Vpageref",
        "subref","fref","Fref","prettyref","fullref","labelcref","labelcpageref","uses"
    };
    return names.contains(cmd);
}

// A literal identifier is a source span. No expansion or string interpolation.
inline bool literal(View name) {
    return !name.empty() && name.size()<=1024 && name.find_first_of("\\{}#%")==View::npos;
}

// Keep the environment spelling as the node name. The kind groups common
// aliases and starred displays, including environments declared in a preamble.
inline View block(View name) {
    if (name.ends_with('*')) name.remove_suffix(1);
    static const Words equations{"equation","align","alignat","flalign","gather","multline",
        "displaymath","eqnarray","subequations","mathpar"};
    static const Words theorems{"theorem","thm","lemma","lem","proposition","prop","corollary",
        "cor","claim","conjecture","axiom","assumption","definition","defn","example",
        "remark","remarks","exercise","problem","situation","fact","notation","observation"};
    if (theorems.contains(name)) return "tex-theorem";
    if (equations.contains(name)) return "tex-equation";
    if (name=="proof") return "tex-proof";
    if (name=="figure" || name=="subfigure") return "tex-figure";
    if (name=="table" || name=="longtable") return "tex-table";
    if (name=="algorithm" || name=="algorithm2e") return "tex-algorithm";
    return {};
}

// Raw code and comment environments never contribute declarations.
inline bool opaque(View name) {
    static const Words names{"verbatim","verbatim*","Verbatim","Verbatim*","BVerbatim","LVerbatim",
        "lstlisting","minted","comment","filecontents","filecontents*","alltt","Highlighting"};
    return names.contains(name);
}
}
