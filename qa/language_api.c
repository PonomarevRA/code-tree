/* Standalone C11 embedder. No filesystem discovery or dynamic plugin loader. */
#include "code_tree.h"
#include <stdio.h>
#include <string.h>

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr,"%d: %s (%s)\n",__LINE__,#expr,ct_last_error()); return 1; \
} } while (0)

static int32_t feed(void *context,ct_change *change) {
    unsigned *requests=context;
    if ((*requests)++) return 0;
    *change=(ct_change){"a.demo","\xf0\x9f\x98\x80 foo foo",12,CT_PUT};
    return 1;
}

/* Error cases deliberately ignore a failed sink operation. The host must
   still fail the build instead of publishing the valid prefix. */
static int32_t parse(void *context,ct_view path,ct_view text,const ct_language_sink *sink) {
    unsigned mode=*(unsigned*)context;
    if (path.size!=6 || text.size!=12) return CT_ERROR;
    ct_view name={text.data+5,3},kind={"function",8};
    uint32_t id=CT_UNRESOLVED;
    if (sink->declare_node(sink->context,5,name,kind,0,&id)!=CT_OK) return CT_ERROR;
    switch (mode) {
        case 1: sink->call(sink->context,id,2,name,0); break;
        case 2: sink->call(sink->context,id+1,9,name,0); break;
        case 3: sink->declare_node(sink->context,5,name,kind,0,&id); break;
        case 4: return CT_ERROR;
        default: return sink->call(sink->context,id,9,name,0);
    }
    return CT_OK;
}

/* An extension attempting to overwrite an existing source coordinate fails. */
static int32_t collision(void *context,ct_view path,ct_view text,const ct_extension_sink *sink) {
    (void)context;
    (void)path;
    (void)text;
    ct_node node;
    if (sink->count!=1 || sink->get_node(sink->context,0,&node)!=CT_OK) return CT_ERROR;
    uint32_t id;
    sink->add_node(sink->context,4,node.name,node.kind,&id);
    return CT_OK;
}

static int32_t python_file(void *context,ct_change *change) {
    if ((*(unsigned*)context)++) return 0;
    *change=(ct_change){"a.py","def f(): pass",13,CT_PUT};
    return 1;
}

/* Two independent extensions of the same language publish local metadata.
   Reversing the registration order must not reorder output IDs. */
static int32_t annotate(void *context,ct_view path,ct_view text,const ct_extension_sink *sink) {
    (void)path;
    (void)text;
    ct_node node;
    if (!sink->count || sink->get_node(sink->context,0,&node)!=CT_OK) return CT_ERROR;
    size_t offset=*(size_t*)context;
    ct_view kind={"marker",6},relation={"marks",5};
    uint32_t id;
    if (sink->add_node(sink->context,offset,node.name,kind,&id)!=CT_OK) return CT_ERROR;
    return sink->link(sink->context,0,id,offset,relation);
}

static int annotations(const char *first,const char *second) {
    size_t a=0,b=9;
    ct_language providers[]={
        {sizeof(ct_language),1,"beta",".py",NULL,annotate,&b},
        {sizeof(ct_language),1,"alpha",".py",NULL,annotate,&a}
    };
    unsigned requests=0;
    ct_options options={sizeof(ct_options),CT_SEMANTIC,0};
    CHECK(ct_ingest_languages(first,NULL,&options,python_file,&requests,providers,2)==CT_OK);
    ct_language reverse[]={providers[1],providers[0]};
    requests=0;
    CHECK(ct_ingest_languages(second,first,NULL,python_file,&requests,reverse,2)==CT_OK);
    ct_snapshot *snapshot=NULL;
    CHECK(ct_open(second,&snapshot)==CT_OK);
    ct_node node;
    CHECK(ct_get_node(snapshot,0,&node)==CT_OK && node.outgoing==2 && node.column==5);
    CHECK(ct_get_node(snapshot,1,&node)==CT_OK);
    CHECK(node.provider.size==10 && !memcmp(node.provider.data,"user-alpha",10));
    CHECK(ct_get_node(snapshot,2,&node)==CT_OK);
    CHECK(node.provider.size==9 && !memcmp(node.provider.data,"user-beta",9));
    ct_close(snapshot);
    return 0;
}

/* Use two new destinations. Every rejected request leaves the second free. */
int main(int argc,char **argv) {
    CHECK(argc==5);
    CHECK(annotations(argv[3],argv[4])==0);
    unsigned mode=0,requests=0;
    ct_language p={sizeof(ct_language),1,"demo",".demo",parse,NULL,&mode};
    ct_options opt={sizeof(ct_options),CT_INFER,0};
    CHECK(ct_ingest_languages(argv[1],NULL,&opt,feed,&requests,&p,1)==CT_OK);
    ct_snapshot *snapshot=NULL;
    CHECK(ct_open(argv[1],&snapshot)==CT_OK);
    ct_node node;
    CHECK(ct_get_node(snapshot,0,&node)==CT_OK);
    CHECK(node.column==4 && node.outgoing==1 && node.incoming==1);
    CHECK(node.provider.size==9 && !memcmp(node.provider.data,"user-demo",9));
    ct_site site;
    CHECK(ct_get_site(snapshot,0,CT_OUTGOING,0,&site)==CT_OK);
    CHECK(site.column==8 && site.target==0);
    ct_close(snapshot);

    requests=0;
    CHECK(ct_ingest(argv[2],argv[1],0,feed,&requests)==CT_INVALID && !requests);
    p.revision=2;
    CHECK(ct_ingest_languages(argv[2],argv[1],NULL,feed,&requests,&p,1)==CT_INVALID && !requests);
    p.revision=1;
    p.extension=".py";
    CHECK(ct_ingest_languages(argv[2],NULL,NULL,feed,&requests,&p,1)==CT_INVALID && !requests);
    p.extension=".demo";
    for (mode=1;mode<=4;++mode) {
        requests=0;
        CHECK(ct_ingest_languages(argv[2],NULL,&opt,feed,&requests,&p,1)==CT_ERROR);
        CHECK(requests==1);
    }
    ct_language addon={sizeof(ct_language),1,"audit",".py",NULL,collision,NULL};
    requests=0;
    CHECK(ct_ingest_languages(argv[2],NULL,NULL,python_file,&requests,&addon,1)==CT_ERROR);
    requests=0;
    CHECK(ct_ingest_languages(argv[2],argv[1],NULL,feed,&requests,&p,1)==CT_OK);
    puts("C language callbacks passed");
    return 0;
}
