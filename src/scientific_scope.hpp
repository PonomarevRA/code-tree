#pragma once
#include "document_scope.hpp"

namespace ct::documents::science {
// A chapter can see declarations in its parent and siblings. Export a
// reverse posting too, so an edit to the list of chapters rebinds them.
inline void start(Output& out,Id root,const String& path) {
    out.define(root,"science:scope:"+path);
    out.dependency("science:scope:"+path);
}

// These declaration facts survive selective loading without source text.
// External documents import labelled targets only, never a parent context.
inline void include(Output& out,Id root,const String& path,bool external=false,View prefix={}) {
    if (external) {
        Writer fields;
        fields.data="science:xr:";
        fields.text(prefix);
        fields.text(path);
        out.define(root,fields.data);
    } else {
        out.define(root,"science:input:"+path);
        // Packages and bibliographies do not inherit a book's context.
        if (!path.ends_with(".bib") && !path.ends_with(".sty") && !path.ends_with(".cls"))
            out.provide("science:scope:"+path);
    }
    out.dependency("science:scope:"+path);
}

// Store each literal name once per site. Fan-out is a property of the
// project, not the number of references times the number of chapters.
inline void define(Output& out,Id id,View domain,View name) {
    out.define(id,"science:"+String(domain)+":"+String(name));
}

inline void use(Output& out,Id owner,Pos pos,View name,View domain) {
    out.reference(owner,pos,name,"science:"+String(domain));
}
}
