/* Example language plugin for CPython-style PEG rules. Only the C header is
   needed. Names are spans in the current input, copied by the sink on emit. */
#include "code_tree.h"
#include <string.h>

static int letter(char c) { return (c>='a' && c<='z') || c=='_'; }
static int word(char c) { return letter(c) || (c>='A' && c<='Z') || (c>='0' && c<='9'); }

/* Skip escaped quotes and multiline action headers, including @trailer. */
static const char *quoted(const char *p, const char *end) {
    char quote=*p;
    int triple=end-p>=3 && p[1]==quote && p[2]==quote;
    p+=triple?3:1;
    while (p<end) {
        if (*p=='\\' && end-p>=2) { p+=2; continue; }
        if (*p==quote) {
            if (!triple) return p+1;
            if (end-p>=3 && p[1]==quote && p[2]==quote) return p+3;
        }
        ++p;
    }
    return NULL;
}

/* Skip optional result type annotations and horizontal whitespace. */
static const char *annotation(const char *p, const char *end) {
    if (p<end && *p=='[') {
        const char *stop=p+1;
        while (stop<end && *stop!=']' && *stop!='\n' && stop-p<256) ++stop;
        if (stop<end && *stop==']') p=stop+1;
    }
    while (p<end && (*p==' ' || *p=='\t')) ++p;
    return p;
}

/* Rule names start in column one. Lowercase references in rule bodies are
   distinct from binding labels, uppercase tokens, literals and C actions. */
static int32_t parse(void *context, ct_view path, ct_view text, const ct_language_sink *sink) {
    (void)context;
    (void)path;
    const char *p=text.data, *end=p+text.size;
    uint32_t owner=CT_UNRESOLVED;
    unsigned braces=0;
    while (p<end) {
        if (*p=='#' && !braces) {
            while (p<end && *p!='\n') ++p;
        } else if (*p=='\'' || *p=='"') {
            p=quoted(p,end);
            if (!p) return CT_INVALID;
        } else if (*p=='{') { ++braces; ++p; }
        else if (*p=='}' && braces) { --braces; ++p; }
        else if (!braces && word(*p)) {
            const char *start=p;
            while (p<end && word(*p)) ++p;
            if (!letter(*start)) continue;
            ct_view name={start,(size_t)(p-start)};
            const char *next=annotation(p,end);
            if (start==text.data || start[-1]=='\n') {
                if (end-next>=6 && !memcmp(next,"(memo)",6)) next=annotation(next+6,end);
                if (next==end || *next!=':') return CT_INVALID;
                ct_view kind={"rule",4};
                if (sink->declare_node(sink->context,start-text.data,name,kind,0,&owner)!=CT_OK) return CT_INVALID;
                p=next+1;
            } else if (next<end && *next=='=') {
                p=next+1;
            } else if (owner!=CT_UNRESOLVED && sink->call(sink->context,owner,start-text.data,name,0)!=CT_OK) {
                return CT_INVALID;
            }
        } else ++p;
    }
    return braces?CT_INVALID:CT_OK;
}

const ct_language *ct_get_language_v1(void) {
    static const ct_language language={sizeof(ct_language),1,"peg",".gram",parse,NULL,NULL};
    return &language;
}
