/* Add a navigation hint for parseName methods in Go parsers. The base
   method remains authoritative. A naming convention is only a hint. */
#include "code_tree.h"
#include <string.h>

/* Move a forward cursor to a UTF-16 graph coordinate in decoded UTF-8. */
static size_t locate(ct_view text,size_t at,uint32_t *line,uint32_t *column,const ct_node *n) {
    while (at<text.size && (*line<n->line || (*line==n->line && *column<n->column))) {
        unsigned char c=(unsigned char)text.data[at++];
        if (c=='\n' || (c=='\r' && (at==text.size || text.data[at]!='\n'))) { ++*line; *column=1; }
        else if ((c&192)!=128) *column+=1+(c>=240);
    }
    return at;
}

/* Anchor the added node on the suffix of the exact method identifier. */
static int32_t extend(void *context,ct_view path,ct_view text,const ct_extension_sink *sink) {
    (void)context;
    (void)path;
    size_t at=0;
    uint32_t line=1,column=1;
    for (uint32_t i=0;i<sink->count;++i) {
        ct_node n;
        if (sink->get_node(sink->context,i,&n)!=CT_OK) return CT_INVALID;
        if (n.kind.size!=6 || memcmp(n.kind.data,"method",6) || n.name.size<=5 ||
            memcmp(n.name.data,"parse",5) || n.name.data[5]<'A' || n.name.data[5]>'Z') continue;
        at=locate(text,at,&line,&column,&n);
        if (line!=n.line || column!=n.column || n.name.size>text.size-at ||
            memcmp(text.data+at,n.name.data,n.name.size)) continue;
        ct_view name={n.name.data+5,n.name.size-5},kind={"production",10},relation={"parses",6};
        uint32_t added;
        if (sink->add_node(sink->context,at+5,name,kind,&added)!=CT_OK ||
            sink->link(sink->context,i,added,at,relation)!=CT_OK) return CT_INVALID;
    }
    return CT_OK;
}

const ct_language *ct_get_language_v1(void) {
    static const ct_language language={sizeof(ct_language),1,"go-rules",".go",NULL,extend,NULL};
    return &language;
}
