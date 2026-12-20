#include <code_tree.h>
#include <stdio.h>
#include <string.h>

/* Keep the input buffers valid until the library requests the next file. */
static int32_t supply(void *context, ct_change *out) {
    static const char source[] =
        "def visit(items):\n"
        "    for item in items:\n"
        "        if item: return lambda: item\n";
    int *sent = context;
    if (*sent) return 0;
    *out = (ct_change){"demo.py", source, sizeof(source)-1, CT_PUT};
    *sent = 1;
    return 1;
}

/* Borrowed views are length-delimited and valid only while the snapshot is open. */
static int print_blocks(const ct_snapshot *snapshot) {
    ct_info info;
    if (ct_get_info(snapshot, &info) != CT_OK) return 1;
    for (uint32_t id = 0; id < info.nodes; ++id) {
        ct_node node;
        if (ct_get_node(snapshot, id, &node) != CT_OK) return 1;
        if (node.kind.size < 10 || memcmp(node.kind.data, "structure:", 10)) continue;
        printf("%u:%u %.*s\n", node.line, node.column, (int)node.kind.size, node.kind.data);
    }
    return 0;
}

/* A new destination is required for every immutable snapshot. */
int main(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "usage: select_blocks NEW_SNAPSHOT\n");
        return 2;
    }
    ct_options config = {sizeof(ct_options), 0, CT_BLOCK_LOOPS | CT_BLOCK_LAMBDAS};
    if (ct_abi_version() != CT_ABI_VERSION || (config.blocks & ~ct_supported_blocks())) {
        fprintf(stderr, "unsupported Code Tree library\n");
        return 1;
    }
    int sent = 0;
    ct_snapshot *snapshot = NULL;
    int status = ct_ingest_ex(argv[1], NULL, &config, supply, &sent);
    if (status == CT_OK) status = ct_open(argv[1], &snapshot);
    if (status == CT_OK) status = print_blocks(snapshot);
    if (status != CT_OK) fprintf(stderr, "%s\n", ct_last_error());
    ct_close(snapshot);
    return status == CT_OK ? 0 : 1;
}
