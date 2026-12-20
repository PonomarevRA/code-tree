/* jBASE BASIC subset. Report external subroutines and literal CALL sites.
   Keep strings, argument expressions, and dynamic target values private. */
#include "code_tree.h"
#include <string.h>

/* This profile only accepts ASCII initials on routine names. */
static int alpha(char c) {
    return (c>='A' && c<='Z') || (c>='a' && c<='z');
}

/* Dotted routine names are common in banking applications. */
static int part(char c) {
    return alpha(c) || (c>='0' && c<='9') || c=='.' || c=='_' || c=='$' || c=='%';
}

/* Skip horizontal padding within a physical line. */
static const char *space(const char *p,const char *end) {
    while (p<end && (*p==' ' || *p=='\t' || *p=='\r')) ++p;
    return p;
}

/* Fold keywords only. Preserve identifier spelling for cross-file lookup. */
static int is(ct_view word,const char *keyword) {
    if (word.size!=strlen(keyword)) return 0;
    for (size_t i=0;i<word.size;++i) {
        char c=word.data[i];
        if (c>='a' && c<='z') c-=32;
        if (c!=keyword[i]) return 0;
    }
    return 1;
}

/* Skip a quoted expression, including doubled and escaped delimiters. */
static const char *literal(const char *p,const char *end) {
    char delimiter=*p++;
    while (p<end) {
        if (delimiter!='\\' && *p=='\\' && p+1<end) { p+=2; continue; }
        if (*p++!=delimiter) continue;
        if (p==end || *p!=delimiter) return p;
        ++p;
    }
    return NULL;
}

/* Count top-level arguments, protecting commas inside calls, array indexes,
   quoted text, and adjacent dynamic-array selectors such as ITEM<1,2>. */
static const char *arguments(const char *p,const char *end,uint32_t *arity) {
    *arity=0;
    p=space(p,end);
    if (p==end || *p!='(') return p;
    p=space(p+1,end);
    if (p<end && *p==')') return p+1;
    const char *start=p;
    *arity=1;
    char close[128]={')'};
    size_t depth=1;
    while (p<end) {
        char c=*p++;
        if (c=='\'' || c=='"' || c=='\\') {
            p=literal(p-1,end);
            if (!p) return NULL;
        } else if (c==close[depth-1]) {
            if (!--depth) return p;
        } else if (c=='(' || c=='[' || (c=='<' && p-1>start && part(p[-2]) && p<end && part(*p))) {
            if (depth==sizeof(close)) return NULL;
            if (c=='(') close[depth++]=')';
            else if (c=='[') close[depth++]=']';
            else close[depth++]='>';
        } else if (c==',' && depth==1) ++*arity;
    }
    return NULL;
}

/* Semicolons separate statements. Only recognize a CALL at a statement
   boundary or immediately after THEN/ELSE. Skip whole comment tails. */
static int32_t line(ct_view text,const char *p,const char *end,uint32_t *owner,
                    const ct_language_sink *sink) {
    int start=1;
    while ((p=space(p,end))<end) {
        if (end-p>1 && *p=='/' && p[1]=='/') break;
        if (start && (*p=='*' || *p=='!')) break;
        if (*p==';') { start=1; ++p; continue; }
        if (*p=='\'' || *p=='"' || *p=='\\') {
            p=literal(p,end);
            if (!p) break;
            start=0;
            continue;
        }
        if (!alpha(*p)) { start=0; ++p; continue; }
        const char *token=p;
        while (p<end && part(*p)) ++p;
        ct_view word={token,(size_t)(p-token)};
        if (start && is(word,"REM")) break;
        int definition=start && (is(word,"SUBROUTINE") || is(word,"SUB"));
        int program=start && is(word,"PROGRAM");
        int call=start && is(word,"CALL");
        start=is(word,"THEN") || is(word,"ELSE");
        if (!definition && !program && !call) continue;
        p=space(p,end);
        if (p==end || *p=='@') continue;
        char quote=call && (*p=='\'' || *p=='"') ? *p : 0;
        const char *name=p+(quote!=0);
        const char *last=name;
        while (last<end && part(*last)) ++last;
        if (last==name || !alpha(*name) || (quote && (last==end || *last!=quote))) continue;
        if (!quote && last<end && !strchr(" \r\t(;",*last)) continue;
        ct_view symbol={name,(size_t)(last-name)};
        uint32_t arity;
        p=arguments(last+(quote!=0),end,&arity);
        if (!p) break;
        if (definition || program) {
            ct_view kind=program?(ct_view){"program",7}:(ct_view){"subroutine",10};
            if (sink->declare_node(sink->context,name-text.data,symbol,kind,arity,owner)!=CT_OK)
                return CT_INVALID;
        } else if (*owner!=CT_UNRESOLVED &&
                   sink->call(sink->context,*owner,name-text.data,symbol,arity)!=CT_OK)
            return CT_INVALID;
    }
    return CT_OK;
}

/* Process each physical line once. Unnamed units have no safe graph owner. */
static int32_t parse(void *ctx,ct_view path,ct_view text,const ct_language_sink *sink) {
    (void)ctx;
    (void)path;
    if (!text.size) return CT_OK;
    const char *p=text.data,*end=p+text.size;
    uint32_t owner=CT_UNRESOLVED;
    while (p<end) {
        const char *next=memchr(p,'\n',(size_t)(end-p));
        if (line(text,p,next?next:end,&owner,sink)!=CT_OK) return CT_INVALID;
        if (!next) break;
        p=next+1;
    }
    return CT_OK;
}

const ct_language *ct_get_language_v2(void) {
    static const ct_language language={sizeof(ct_language)|CT_LANGUAGE_V2|CT_LANGUAGE_NO_DOCS,
                                       1,"jbc",".jbc",parse,NULL,NULL};
    return &language;
}
