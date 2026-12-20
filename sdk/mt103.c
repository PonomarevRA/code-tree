/* SWIFT FIN MT103 envelope and block 4 field names. No value is emitted,
   including when the source is a standalone text block or field list. */
#include "code_tree.h"
#include <string.h>

/* Skip a header or trailer block without copying nested blocks or values. */
static const char *skip_block(const char *p,const char *end) {
    size_t depth=1;
    p+=3;
    while (p<end) {
        if (*p=='{') ++depth;
        else if (*p=='}' && !--depth) return p+1;
        ++p;
    }
    return NULL;
}

/* Locate a text block, checking the type in block 2 when available. */
static const char *header(const char *p,const char *end,int *framed) {
    *framed=0;
    while (p<end) {
        if (*p=='\r' || *p=='\n' || *p==' ' || *p=='\t') { ++p; continue; }
        if (*p==':' && !*framed) return p;
        if (end-p<3 || *p!='{' || p[2]!=':') return NULL;
        *framed=1;
        if (p[1]=='4') return p+3;
        if (p[1]<'1' || p[1]>'3') return NULL;
        if (p[1]=='2' && (end-p<8 || (p[3]!='I' && p[3]!='O') || memcmp(p+4,"103",3))) return NULL;
        p=skip_block(p,end);
        if (!p) return NULL;
    }
    return NULL;
}

/* Recognize complete tags only at column one. Continuations are opaque,
   including apparent tags embedded in the middle of an unstructured line. */
static ct_view field(const char *p,size_t size) {
    static const char *const tags[]={
        "20","13C","23B","23E","26T","32A","33B","36","50A","50F","50K","51A",
        "52A","52D","53A","53B","53D","54A","54B","54D","55A","55B","55D",
        "56A","56C","56D","57A","57B","57C","57D","59","59A","59F","70",
        "71A","71F","71G","72","77B","77T"
    };
    if (size>=4 && *p==':') {
        for (size_t i=0;i<sizeof(tags)/sizeof(*tags);++i) {
            size_t n=strlen(tags[i]);
            if (size>=n+2 && p[n+1]==':' && !memcmp(tags[i],p+1,n)) return (ct_view){tags[i],n};
        }
    }
    return (ct_view){NULL,0};
}

/* Each field occurrence gets its own ID. The first colon belongs to the
   message when no envelope was supplied, and digits anchor the field. */
static int32_t parse(void *ctx,ct_view path,ct_view text,const ct_language_sink *sink) {
    (void)ctx;
    (void)path;
    if (!text.size) return CT_OK;
    int framed;
    const char *end=text.data+text.size;
    const char *p=header(text.data,end,&framed);
    if (!p) return CT_INVALID;
    ct_view name={"MT103",5},kind={"message",7};
    uint32_t owner;
    if (sink->declare_node(sink->context,0,name,kind,0,&owner)!=CT_OK) return CT_INVALID;
    unsigned fields=0;
    while (p<end) {
        const char *next=memchr(p,'\n',(size_t)(end-p));
        size_t length=(size_t)((next?next:end)-p);
        if (length>=2 && !memcmp(p,"-}",2)) {
            const char *tail=p+2;
            while (tail<end && (*tail=='\r' || *tail=='\n')) ++tail;
            if (end-tail>=3 && !memcmp(tail,"{5:",3)) {
                tail=skip_block(tail,end);
                if (!tail) return CT_INVALID;
                while (tail<end && (*tail=='\r' || *tail=='\n')) ++tail;
            }
            return fields && tail==end ? CT_OK : CT_INVALID;
        }
        ct_view tag=field(p,length);
        if (tag.size) {
            uint32_t id;
            size_t offset=(size_t)(p-text.data)+1;
            ct_view type={"field",5},relation={"has-field",9};
            if (sink->declare_node(sink->context,offset,tag,type,0,&id)!=CT_OK ||
                sink->link(sink->context,owner,id,offset,relation)!=CT_OK) return CT_INVALID;
            ++fields;
        }
        if (!next) break;
        p=next+1;
    }
    return !framed && fields ? CT_OK : CT_INVALID;
}

const ct_language *ct_get_language_v2(void) {
    static const ct_language language={sizeof(ct_language)|CT_LANGUAGE_V2|CT_LANGUAGE_NO_DOCS,
                                       1,"mt103",".mt103",parse,NULL,NULL};
    return &language;
}
