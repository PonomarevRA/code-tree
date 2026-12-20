/* Interline PNR service lines. Publish the kind of request and recipient
   scope. Never send a passenger value, free text or carrier code to the sink. */
#include "code_tree.h"
#include <string.h>

/* Skip horizontal padding within a physical line. */
static const char *space(const char *p,const char *end) {
    while (p<end && (*p==' ' || *p=='\t')) ++p;
    return p;
}

/* Accept two ASCII designator characters. Do not infer a recipient from
   malformed input or store the two bytes in an identifier. */
static int carrier(char c) {
    return (c>='A' && c<='Z') || (c>='0' && c<='9');
}

/* Keep a closed vocabulary. Unknown service codes still count as SSRs. */
static ct_view service(const char *p) {
    static const char *const codes[]={"CTCE","CTCM","CTCR","DOCS","DOCO","DOCA","OTHS","TKNE"};
    for (size_t i=0;i<sizeof(codes)/sizeof(*codes);++i)
        if (!memcmp(p,codes[i],4)) return (ct_view){codes[i],4};
    return (ct_view){NULL,0};
}

/* Match the spaced SSR code/carrier or OSI carrier prefix at line start.
   Stop once routing is known. The remainder is opaque even if it contains
   what looks like another service line. */
static int32_t line(ct_view text,const char *p,const char *end,const ct_language_sink *sink) {
    p=space(p,end);
    if (p<end && *p=='>') p=space(p+1,end);
    if (end-p<4 || p[3]!=' ') return CT_OK;
    int ssr=!memcmp(p,"SSR",3);
    if (!ssr && memcmp(p,"OSI",3)) return CT_OK;
    const char *start=p;
    p=space(p+3,end);
    const char *code=p;
    if (ssr) {
        if (end-p<5 || p[4]!=' ') return CT_OK;
        for (int i=0;i<4;++i) if (p[i]<'A' || p[i]>'Z') return CT_OK;
        p=space(p+4,end);
    }
    if (end-p<4 || !carrier(p[0]) || !carrier(p[1]) || p[2]!=' ' || space(p+2,end)==end)
        return CT_OK;
    ct_view tag={start,3},kind={"element",7};
    uint32_t owner,id;
    if (sink->declare_node(sink->context,start-text.data,tag,kind,0,&owner)!=CT_OK) return CT_INVALID;
    if (ssr) {
        ct_view name=service(code);
        ct_view type={"service",7},relation={"requests",8};
        if (name.size &&
            (sink->declare_node(sink->context,code-text.data,name,type,0,&id)!=CT_OK ||
             sink->link(sink->context,owner,id,code-text.data,relation)!=CT_OK)) return CT_INVALID;
    }
    ct_view scope=!memcmp(p,"YY",2)?(ct_view){"all",3}:(ct_view){"specific",8};
    ct_view type={"recipient",9},relation={"addresses",9};
    if (sink->declare_node(sink->context,p-text.data,scope,type,0,&id)!=CT_OK) return CT_INVALID;
    return sink->link(sink->context,owner,id,p-text.data,relation);
}

/* A record can contain ordinary PNR lines alongside SSR and OSI entries.
   Unrecognized lines have no structural meaning in this profile. */
static int32_t parse(void *ctx,ct_view path,ct_view text,const ct_language_sink *sink) {
    (void)ctx;
    (void)path;
    if (!text.size) return CT_OK;
    const char *p=text.data,*end=p+text.size;
    while (p<end) {
        const char *next=memchr(p,'\n',(size_t)(end-p));
        const char *last=next?next:end;
        if (last>p && last[-1]=='\r') --last;
        if (line(text,p,last,sink)!=CT_OK) return CT_INVALID;
        if (!next) break;
        p=next+1;
    }
    return CT_OK;
}

const ct_language *ct_get_language_v2(void) {
    static const ct_language language={sizeof(ct_language)|CT_LANGUAGE_V2|CT_LANGUAGE_NO_DOCS,
                                       1,"pnr",".pnr",parse,NULL,NULL};
    return &language;
}
