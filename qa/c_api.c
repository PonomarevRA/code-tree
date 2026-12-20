/* This consumer compiles as plain C11 and links only to the public ABI. */
#include "code_tree.h"
#include <stdio.h>
#include <string.h>

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr,"%d: %s (%s)\n",__LINE__,#expr,ct_last_error()); return 1; \
} } while (0)

/* Supply a dependent file before its provider and never create a source tree. */
static int32_t feed(void *context, ct_change *out) {
    unsigned *step=context;
    switch ((*step)++) {
        case 0: out->path="a.py"; out->data="from b import f\ndef run(): f()"; break;
        case 1: out->path="b.py"; out->data="def f(): pass"; break;
        default: return 0;
    }
    out->size=strlen(out->data);
    return 1;
}

/* Force cancellation after the core has consumed one valid input. */
static int32_t cancel(void *context, ct_change *out) {
    return *(unsigned *)context ? -1 : feed(context,out);
}

/* The callback lends the core a single Python file until EOF. */
static int32_t loop_file(void *context, ct_change *out) {
    unsigned *step=context;
    if ((*step)++) return 0;
    out->path="loop.py";
    out->data="def work(xs):\n    for x in xs:\n        if x: break";
    out->size=strlen(out->data);
    out->operation=CT_PUT;
    return 1;
}

/* Check a future caller's larger options record against the public prefix. */
static int check_blocks(const char *directory) {
    struct { ct_options options; uint32_t extension; } request={
        {sizeof(request),0,CT_BLOCK_LOOPS},UINT32_MAX
    };
    unsigned step=0;
    ct_snapshot *snapshot=NULL;
    uint32_t id;
    size_t count;
    CHECK(ct_supported_flags()==(CT_SEMANTIC|CT_INFER|CT_DOCS|CT_STRUCTURE));
    CHECK(ct_supported_blocks()==CT_BLOCK_ALL);
    CHECK(ct_ingest_ex(directory,NULL,&request.options,loop_file,&step)==CT_OK);
    CHECK(ct_open(directory,&snapshot)==CT_OK);
    CHECK(ct_exact(snapshot,"foreach",&id,1,&count)==CT_OK && count==1);
    CHECK(ct_exact(snapshot,"if",&id,1,&count)==CT_OK && !count);
    ct_close(snapshot);
    return 0;
}

/* Verify both ends, bounds checks and error handling through the shared library. */
/* No snapshot or NUL terminator is required for recognition. */
static int check_detection(void) {
    ct_detection result;
    ct_view empty={0};
    ct_view sql={"SELECT id FROM users!",20};
    CHECK(ct_detect_language(sql,empty,&result)==CT_OK);
    CHECK(result.language.size==3 && !memcmp(result.language.data,"sql",3));
    CHECK(result.score>0 && result.score<=100 && result.reason.size>0);
    ct_view saved=result.language;
    CHECK(ct_detect_language(empty,empty,&result)==CT_OK);
    CHECK(result.score==0 && result.language.size==7 && !memcmp(result.language.data,"unknown",7));
    CHECK(!memcmp(saved.data,"sql",3));
    CHECK(ct_detect_language((ct_view){NULL,1},empty,&result)==CT_INVALID);
    CHECK(!result.language.data && *ct_last_error());
    CHECK(ct_detect_language((ct_view){"\xff",1},empty,&result)==CT_INVALID);
    CHECK(ct_detect_language(sql,(ct_view){"abc",257},&result)==CT_INVALID);
    CHECK(ct_detect_language(sql,empty,NULL)==CT_INVALID);
    return 0;
}

int main(int argc, char **argv) {
    unsigned step=0;
    ct_snapshot *snapshot=NULL;
    ct_info info;
    ct_node node;
    ct_site site;
    uint32_t caller, target;
    size_t count;
    char stable[CT_STABLE_SIZE];
    CHECK(check_detection()==0);
    CHECK((argc==2 || argc==3) && ct_abi_version()==CT_ABI_VERSION);
    if (argc==3) CHECK(check_blocks(argv[2])==0);
    CHECK(ct_open(argv[1],&snapshot)==CT_ERROR && !snapshot && *ct_last_error());
    CHECK(ct_ingest(argv[1],NULL,0,cancel,&step)==CT_ABORTED && step==1);
    step=0;
    CHECK(ct_ingest(argv[1],NULL,0,feed,&step)==CT_OK);
    CHECK(ct_open(argv[1],&snapshot)==CT_OK && snapshot);
    CHECK(ct_verify(snapshot)==CT_OK);
    CHECK(ct_get_info(snapshot,&info)==CT_OK);
    CHECK(info.nodes>=2 && info.edges==1 && info.sites==1 && info.metadata_json.size);
    CHECK(ct_exact(snapshot,"run",&caller,1,&count)==CT_OK && count==1);
    CHECK(ct_exact(snapshot,"f",&target,1,&count)==CT_OK && count==1);
    CHECK(ct_get_node(snapshot,caller,&node)==CT_OK && node.outgoing==1);
    CHECK(node.name.size==3 && !memcmp(node.name.data,"run",3));
    CHECK(ct_get_site(snapshot,caller,CT_OUTGOING,0,&site)==CT_OK);
    CHECK(site.source==caller && site.target==target);
    CHECK(ct_get_site(snapshot,target,CT_INCOMING,0,&site)==CT_OK);
    CHECK(site.source==caller && site.target==target);
    CHECK(ct_stable_id(snapshot,target,stable)==CT_OK && strlen(stable)==32);
    CHECK(ct_get_site(snapshot,target,CT_INCOMING,1,&site)==CT_INVALID);
    CHECK(ct_get_node(snapshot,CT_UNRESOLVED,&node)==CT_INVALID);
    uint32_t found;
    CHECK(ct_find_stable(snapshot,"f",stable,&found)==CT_OK && found==target);
    CHECK(ct_find_stable(snapshot,"run",stable,&found)==CT_OK && found==CT_UNRESOLVED);
    CHECK(ct_find_stable(snapshot,"f","bad",&found)==CT_INVALID);
    CHECK(ct_get_info(NULL,&info)==CT_INVALID && *ct_last_error());
    CHECK(ct_exact(snapshot,"absent",&caller,1,&count)==CT_OK && !count && !*ct_last_error());
    ct_close(snapshot);
    ct_close(NULL);
    puts("C11 ABI passed");
    return 0;
}
