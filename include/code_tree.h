#ifndef CODE_TREE_H
#define CODE_TREE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CT_VERSION "0.1.7"
#define CT_ABI_VERSION 1u
/* Revision of persisted analysis rules. It can advance within ABI 1. */
#define CT_INDEX_SIGNATURE "CTI021"
#define CT_UNRESOLVED UINT32_MAX
#define CT_STABLE_SIZE 33u

typedef struct ct_snapshot ct_snapshot;

/* All status values are returned as int32_t, independent of compiler enum size.
   CT_MORE returns a valid prefix. Negative results indicate failure. */
enum { CT_OK = 0, CT_MORE = 1, CT_INVALID = -1, CT_ERROR = -2, CT_ABORTED = -3 };
enum { CT_OUTGOING = 0, CT_INCOMING = 1 };
/* CT_STRUCTURE selects all structural blocks and implies CT_SEMANTIC. */
enum { CT_SEMANTIC = 1, CT_INFER = 2, CT_DOCS = 4, CT_STRUCTURE = 8 };
enum { CT_PUT = 0, CT_DELETE = 1 };

/* Independently selectable syntax groups. Follow outgoing contains edges.
   A disabled group leaves its children under the nearest enabled ancestor. */
enum {
    CT_BLOCK_GENERICS = 1, CT_BLOCK_BRANCHES = 2, CT_BLOCK_LOOPS = 4,
    CT_BLOCK_LAMBDAS = 8, CT_BLOCK_ALL = 15
};

/* Zero-initialize and set size to sizeof(ct_options). Additional trailing
   bytes are ignored. Use either CT_STRUCTURE in flags or an explicit blocks
   mask. Any nonzero blocks mask implies CT_SEMANTIC. */
typedef struct {
    uint32_t size, flags, blocks;
} ct_options;

/* Borrowed UTF-8 views, possibly without a trailing NUL, valid until ct_close. */
typedef struct { const char *data; size_t size; } ct_view;

/* Detect one decoded UTF-8 fragment without opening a snapshot. The optional
   context is an API name or source prefix, at most 256 bytes. The fragment
   is limited to 16384 bytes. NULL data is valid only at size zero.
   The result views are static. CT_OK with language "unknown" and score 0
   means insufficient evidence. Scores up to 100 are heuristic. */
typedef struct {
    ct_view language, reason;
    uint32_t score;
} ct_detection;
int32_t ct_detect_language(ct_view fragment, ct_view context, ct_detection *result);

typedef struct {
    uint32_t line, column, outgoing, incoming;
    ct_view file, name, kind, signature, provider;
} ct_node;
typedef struct {
    uint32_t source, target, line, column;
    ct_view name, reason;
} ct_site;
typedef struct {
    uint32_t nodes, edges, sites;
    ct_view metadata_json;
} ct_info;

/* One relative NUL-terminated UTF-8 path per change. The body (UTF-8 or BOM-marked UTF-16, binary .blend) may be NULL
   at size zero and must be empty for CT_DELETE. Keep both buffers alive until
   the next callback or the return from ct_ingest, whichever comes first. */
typedef struct {
    const char *path;
    const char *data;
    size_t size;
    uint32_t operation;
} ct_change;
/* Return 1 to supply a change, 0 at EOF, any other value to abort. */
typedef int32_t (*ct_next)(void *context, ct_change *change);

uint32_t ct_abi_version(void);
/* Bit masks accepted by this build in ct_options.flags and .blocks. */
uint32_t ct_supported_flags(void);
uint32_t ct_supported_blocks(void);
/* Read after a failure, before the next status-returning call on this thread. */
const char *ct_last_error(void);

/* Create a fresh directory atomically. Pass NULL previous for an initial
   incremental build. Updates inherit all options and require flags == 0. */
int32_t ct_ingest(const char *destination, const char *previous, uint32_t flags,
                  ct_next next, void *context);

/* Same streaming and publication contract as ct_ingest. For a new build,
   NULL options means all optional features are off. Updates require NULL
   options and inherit the original settings. A short size, unknown bits or
   conflicting selections return CT_INVALID before the first callback. */
int32_t ct_ingest_ex(const char *destination, const char *previous, const ct_options *options,
                     ct_next next, void *context);

/* User parsers are scoped to one ingest. File and sink views are borrowed for
   the duration of parse. Names/kinds passed to the sink are copied immediately.
   Report zero-based byte offsets into the decoded UTF-8 input, in ascending
   order per event type. Source ids are local to this file. Calls resolve by
   language id, exact name and arity, including across files. */
typedef struct {
    void *context;
    int32_t (*declare_node)(void *context, size_t offset, ct_view name, ct_view kind,
                            uint32_t arity, uint32_t *id);
    int32_t (*call)(void *context, uint32_t source, size_t offset, ct_view name, uint32_t arity);
    /* V2 only. Connect two previously emitted local declarations without
       lookup by name. The graph relation is prefixed by the provider ID. */
    int32_t (*link)(void *context, uint32_t source, uint32_t target,
                    size_t offset, ct_view relation);
} ct_language_sink;

/* Return CT_OK even for an intentionally empty result. Any other return or
   failed sink operation aborts the entire build without invoking inference. */
typedef int32_t (*ct_parse_file)(void *context, ct_view path, ct_view text,
                                 const ct_language_sink *sink);
/* Augmenters see a read-only snapshot of the declarations of this file.
   The synthetic module is excluded. Its other nodes keep their local IDs.
   get_node views live until the callback returns. Site counts are zero
   because binding is deferred. Added nodes and links stay file-local. */
typedef struct {
    void *context;
    uint32_t count;
    int32_t (*get_node)(void *context, uint32_t id, ct_node *out);
    int32_t (*add_node)(void *context, size_t offset, ct_view name, ct_view kind, uint32_t *id);
    int32_t (*link)(void *context, uint32_t source, uint32_t target, size_t offset, ct_view relation);
} ct_extension_sink;
typedef int32_t (*ct_augment_file)(void *context, ct_view path, ct_view text,
                                   const ct_extension_sink *sink);

/* OR these flags into size. A V1 host checks the exact size and therefore
   rejects V2 before invoking a parser that expects the longer sink. V2 is
   for parse only. NO_DOCS also skips the core's source-comment extraction. */
#define CT_LANGUAGE_V2 UINT32_C(0x80000000)
#define CT_LANGUAGE_NO_DOCS UINT32_C(0x40000000)
/* Choose exactly one of parse (new suffix) and augment (built-in suffix). */
typedef struct {
    uint32_t size, revision; /* sizeof(ct_language) | flags, and nonzero parser revision */
    const char *id, *extension; /* e.g. "peg", ".gram". Case sensitive. */
    ct_parse_file parse;
    ct_augment_file augment;
    void *context;
} ct_language;

/* An explicitly loaded CLI library exports the C function
   const ct_language *ct_get_language_v1(void) with a static descriptor.
   V2 plugins export ct_get_language_v2 instead and set CT_LANGUAGE_V2. */
typedef const ct_language *(*ct_language_entry)(void);

/* Like ct_ingest_ex. Supply the same extension/id/revision set on updates.
   Callbacks run synchronously and must not retain views or throw exceptions. */
int32_t ct_ingest_languages(const char *destination, const char *previous,
                            const ct_options *options, ct_next next, void *context,
                            const ct_language *languages, size_t count);

/* Open a trusted immutable snapshot. On failure *out is NULL. Close once after
   all readers finish. ct_close(NULL) is allowed. */
int32_t ct_open(const char *directory, ct_snapshot **out);
void ct_close(ct_snapshot *snapshot);
/* Check the graph body, locations and edge indexes, excluding sidecars. */
int32_t ct_verify(const ct_snapshot *snapshot);
int32_t ct_get_info(const ct_snapshot *snapshot, ct_info *out);

/* Exact, case-sensitive UTF-8 lookup in graph order. Supply 1..10000 slots.
   *count is the number written. Zero matches returns CT_OK. */
int32_t ct_exact(const ct_snapshot *snapshot, const char *name, uint32_t *ids,
                 size_t capacity, size_t *count);
/* Node IDs are zero-based snapshot-local ordinals. Coordinates are one-based.
   Outgoing counts include unresolved sites with target == CT_UNRESOLVED. */
int32_t ct_get_node(const ct_snapshot *snapshot, uint32_t id, ct_node *out);
/* Read one zero-based site in CT_OUTGOING or CT_INCOMING order. Both directions
   preserve the original source and target, including parallel edges. */
int32_t ct_get_site(const ct_snapshot *snapshot, uint32_t id, uint32_t direction,
                    uint32_t index, ct_site *out);

/* Optional ABI 1 extension. Resolve these symbols at runtime for older builds.
   Read exactly count (1..10000) records starting at zero-based first from a
   verified graph. Use ct_info.nodes or ct_info.sites as the exclusive limit.
   Sites concatenate all CT_OUTGOING lists in node order, including duplicates
   and unresolved sites. The relation matches export and is empty for unresolved
   sites. All views are borrowed until ct_close. Supply count writable slots.
   Invalid ranges return CT_INVALID. Discard the entire buffer on any error. */
typedef struct {
    ct_site site;
    ct_view relation;
} ct_site_fact_v1;
int32_t ct_get_nodes_v1(const ct_snapshot *snapshot, uint32_t first,
                        size_t count, ct_node *out);
int32_t ct_get_sites_v1(const ct_snapshot *snapshot, uint32_t first,
                        size_t count, ct_site_fact_v1 *out);

enum { CT_PATH_FORWARD = 0, CT_PATH_REVERSE = 1, CT_PATH_BOTH = 2 };
enum {
    CT_PATH_FOUND = 0, CT_PATH_NONE = 1,
    CT_PATH_DEPTH_EXHAUSTED = 2, CT_PATH_BUDGET_EXHAUSTED = 3
};
typedef struct {
    uint32_t status;
    size_t length, examined;
} ct_path_result;

/*
   Find one shortest path from start to goal in a single snapshot. Pass a
   CT_PATH direction, depth 0..10000 edges and budget 1..10000 resolved edge
   examinations. CT_PATH_BOTH considers outgoing sites first at each node.
   On CT_OK or CT_MORE, result holds the search status, full route length
   (zero for misses and identity) and number of examined edges. Copy up to
   capacity sites into path, in traversal order with original source/target.
   Pass NULL path only at zero capacity. CT_MORE indicates a short buffer.
   Views in path refer to the snapshot. Bad arguments return CT_INVALID.
*/
int32_t ct_shortest_path(const ct_snapshot *snapshot, uint32_t start, uint32_t goal,
                         uint32_t direction, size_t depth, size_t budget,
                         ct_site *path, size_t capacity, ct_path_result *result);

/* Write 32 lowercase hex digits followed by NUL to caller-owned storage. */
int32_t ct_stable_id(const ct_snapshot *snapshot, uint32_t id, char out[CT_STABLE_SIZE]);

/* Look up a known name and stable ID in another revision. Pass NUL-terminated
   strings. CT_OK with CT_UNRESOLVED means absent. No ordinal is guessed. */
int32_t ct_find_stable(const ct_snapshot *snapshot, const char *name,
                       const char *stable, uint32_t *out);

/* C# value flow over a trusted native incremental snapshot. Use one handle
   per immutable source generation. Serialize queries and never reenter the
   same handle from a callback. Close after the last query, including errors. */
typedef struct ct_flow ct_flow;
enum { CT_FLOW_BACKWARD = 0, CT_FLOW_FORWARD = 1, CT_FLOW_BOTH = 2 };

/* Callbacks run synchronously. Return CT_OK to continue, anything else to
   abort (CT_ABORTED). Path and JSON views expire when the callback returns.
   Supply raw bytes as for ct_ingest, valid until the next read or the end
   of this query. Only requested files are read. Cached facts may be reused. */
typedef int32_t (*ct_flow_read)(void *context, ct_view path, ct_view *bytes);
typedef int32_t (*ct_flow_write)(void *context, ct_view json);

/* Supply exactly one of a source directory or a read callback. Keep read
   and its context alive until close. On failure *out is NULL. */
int32_t ct_flow_open(const char *snapshot, const char *root, ct_flow_read read,
                     void *context, ct_flow **out);
void ct_flow_close(ct_flow *flow);

/* Pass 1..64 NUL-terminated UTF-8 path.cs:line:column points relative to
   root (one-based UTF-16) and budget 1..100000. On success write receives
   one JSON document whose status is complete, partial or budget-exhausted.
   Invalid arguments return CT_INVALID. Stale source bytes return CT_ERROR.
   A failed analysis never calls write. See ct_last_error for details. */
int32_t ct_flow_query(ct_flow *flow, const char *const *points, size_t count,
                      uint32_t direction, size_t budget, ct_flow_write write, void *context);

#ifdef __cplusplus
}
#endif
#endif
