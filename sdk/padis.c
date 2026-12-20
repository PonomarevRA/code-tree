/* Structural reader for interactive travel reservations and PADIS PNRGOV.
   No data element value, locator or passenger name becomes graph text. */
#include "code_tree.h"
#include <string.h>

typedef struct { char component,element,release,stop; } Separators;
typedef struct {
    int interactive;
    uint32_t owner,segments;
    ct_view reference;
} Message;

/* Compare EDIFACT elements verbatim, including escaped characters. */
static int equal(ct_view a,ct_view b) {
    return a.size==b.size && !memcmp(a.data,b.data,a.size);
}

/* Return a borrowed slice up to an unescaped delimiter. An escaped
   terminator in remark text cannot start a fictitious new segment. */
static ct_view take(const char **cursor,const char *end,char delimiter,char release) {
    const char *start=*cursor;
    const char *p=start;
    while (p<end && *p!=delimiter) {
        if (*p==release && p+1<end) ++p;
        ++p;
    }
    *cursor=p<end?p+1:p;
    return (ct_view){start,(size_t)(p-start)};
}

/* UIH starts with the message identifier. UNH carries the reference first.
   Only recognized type codes are published. */
static int begin(Message *m,int interactive,size_t offset,ct_view first,ct_view second,
                 Separators sep,const ct_language_sink *sink) {
    ct_view type=interactive?first:second;
    const char *p=type.data;
    type=take(&p,p+type.size,sep.component,sep.release);
    if (interactive) {
        if (!equal(type,(ct_view){"RESREQ",6}) && !equal(type,(ct_view){"RESRSP",6})) return 0;
    } else if (!equal(type,(ct_view){"PNRGOV",6}) || !first.size) return 0;
    m->interactive=interactive;
    m->reference=interactive?second:first;
    m->segments=1;
    ct_view kind={"message",7};
    return sink->declare_node(sink->context,offset,type,kind,0,&m->owner)==CT_OK;
}

/* Compare header and trailer references only in memory. UIT's count is
   optional. When present both forms count the header and trailer. */
static int finish(Message *m,ct_view first,ct_view second) {
    ct_view ref=m->interactive?first:second;
    ct_view count=m->interactive?second:first;
    if (!equal(m->reference,ref) || count.size>10) return 0;
    if (!count.size) return m->interactive;
    uint64_t n=0;
    for (size_t i=0;i<count.size;++i) {
        char c=count.data[i];
        if (c<'0' || c>'9') return 0;
        n=n*10+(unsigned)(c-'0');
    }
    return n==m->segments+1;
}

/* A closed tag vocabulary prevents arbitrary payload fragments from
   appearing in the graph. Unknown segments still count toward the trailer. */
static int segment(Message *m,ct_view tag,size_t offset,const ct_language_sink *sink) {
    static const char *const known[]={
        "MSD","MSG","ORG","RCI","NUN","CRI","TVL","TIF","SSR","IFT","EQN","ITM",
        "SRC","DAT","ADD","EBD","ABI","LTS","FTI","REF","FAR","TKT","TRA","RPI",
        "APD","TRI","SAC","MON","PTK","TXD","FOP","TBD","SSD","PDT","PMT","ODI",
        "TDI","NME","PLI","HDI","MOV","TFF","ERP","ERC","ERR","FTX"
    };
    ++m->segments;
    for (size_t i=0;i<sizeof(known)/sizeof(*known);++i) {
        if (memcmp(tag.data,known[i],3)) continue;
        uint32_t id;
        ct_view kind={"segment",7},relation={"has-segment",11};
        if (sink->declare_node(sink->context,offset,tag,kind,0,&id)!=CT_OK) return 0;
        return sink->link(sink->context,m->owner,id,offset,relation)==CT_OK;
    }
    return 1;
}

/* Accept a message or a sequence of messages inside interchange wrappers.
   Only UNH/UNT and UIH/UIT pairs control the graph hierarchy. */
static int consume(Message *m,Separators sep,ct_view raw,size_t offset,const ct_language_sink *sink) {
    const char *p=raw.data,*end=p+raw.size;
    ct_view tag=take(&p,end,sep.element,sep.release);
    if (tag.size!=3) return 0;
    for (int i=0;i<3;++i) if (tag.data[i]<'A' || tag.data[i]>'Z') return 0;
    ct_view first=take(&p,end,sep.element,sep.release);
    ct_view second=take(&p,end,sep.element,sep.release);
    int interactive=!memcmp(tag.data,"UIH",3);
    if (interactive || !memcmp(tag.data,"UNH",3))
        return !m->segments && begin(m,interactive,offset,first,second,sep,sink);
    int uiEnd=!memcmp(tag.data,"UIT",3);
    if (uiEnd || !memcmp(tag.data,"UNT",3)) {
        if (!m->segments || m->interactive!=uiEnd || !finish(m,first,second)) return 0;
        m->segments=0;
        return 1;
    }
    if (!m->segments) {
        return !memcmp(tag.data,"UNB",3) || !memcmp(tag.data,"UNG",3) ||
               !memcmp(tag.data,"UNE",3) || !memcmp(tag.data,"UNZ",3) ||
               !memcmp(tag.data,"UIB",3) || !memcmp(tag.data,"UIZ",3);
    }
    return segment(m,tag,offset,sink);
}

/* Parse UNA service characters once, then pass each nonempty segment to
   the state machine. Require a real terminator even on the final segment. */
static int32_t parse(void *ctx,ct_view path,ct_view text,const ct_language_sink *sink) {
    (void)ctx;
    (void)path;
    if (!text.size) return CT_OK;
    const char *p=text.data,*end=p+text.size;
    Separators sep={':','+','?','\''};
    if (end-p>=9 && !memcmp(p,"UNA",3)) {
        sep=(Separators){p[3],p[4],p[6],p[8]};
        const char chars[]={sep.component,sep.element,sep.release,sep.stop};
        for (size_t i=0;i<sizeof(chars);++i)
            if (chars[i]<33 || chars[i]>126 || memchr(chars,chars[i],i)) return CT_INVALID;
        p+=9;
    }
    Message message={0};
    while (p<end) {
        if (*p=='\r' || *p=='\n' || *p==' ' || *p=='\t') { ++p; continue; }
        size_t offset=(size_t)(p-text.data);
        ct_view raw=take(&p,end,sep.stop,sep.release);
        if (raw.data+raw.size==end || !consume(&message,sep,raw,offset,sink)) return CT_INVALID;
    }
    return message.segments?CT_INVALID:CT_OK;
}

const ct_language *ct_get_language_v2(void) {
    static const ct_language language={sizeof(ct_language)|CT_LANGUAGE_V2|CT_LANGUAGE_NO_DOCS,
                                       1,"padis",".padis",parse,NULL,NULL};
    return &language;
}
