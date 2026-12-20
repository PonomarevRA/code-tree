/* A minimal whole-file parser for .steps. Each task owns subsequent calls.
   Names are ASCII identifiers. Blank lines and full-line comments are ignored. */
#include "code_tree.h"
#include <string.h>

/* Keep classification independent of locale and the signedness of char. */
static int initial(char c) {
    return c == '_' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

/* Accept spaces and tabs between tokens but never cross a line boundary. */
static size_t skip_space(const char *data, size_t pos, size_t end) {
    while (pos < end && (data[pos] == ' ' || data[pos] == '\t')) ++pos;
    return pos;
}

/* Report offsets into the original view. Only the owner ID survives a line. */
static int32_t parse(void *context, ct_view path, ct_view text, const ct_language_sink *sink) {
    (void)context;
    (void)path;
    uint32_t owner = CT_UNRESOLVED;
    size_t pos = 0;
    while (pos < text.size) {
        size_t end = pos;
        while (end < text.size && text.data[end] != '\n' && text.data[end] != '\r') ++end;
        size_t word = skip_space(text.data, pos, end);
        pos = end + (end < text.size);
        if (word == end || text.data[word] == '#') continue;

        if (end - word < 6) return CT_INVALID;
        int task = memcmp(text.data + word, "task", 4) == 0;
        if (!task && memcmp(text.data + word, "call", 4) != 0) return CT_INVALID;
        size_t start = skip_space(text.data, word + 4, end);
        if (start == word + 4 || start == end || !initial(text.data[start])) return CT_INVALID;
        size_t stop = start + 1;
        while (stop < end && (initial(text.data[stop]) ||
               (text.data[stop] >= '0' && text.data[stop] <= '9'))) ++stop;
        if (skip_space(text.data, stop, end) != end) return CT_INVALID;

        ct_view name = {text.data + start, stop - start};
        if (task) {
            ct_view kind = {"task", 4};
            if (sink->declare_node(sink->context, start, name, kind, 0, &owner) != CT_OK)
                return CT_INVALID;
        } else {
            if (owner == CT_UNRESOLVED) return CT_INVALID;
            if (sink->call(sink->context, owner, start, name, 0) != CT_OK) return CT_INVALID;
        }
    }
    return CT_OK;
}

/* The descriptor lives until the host unloads this trusted library. */
const ct_language *ct_get_language_v1(void) {
    static const ct_language language = {
        .size = sizeof(ct_language), .revision = 1, .id = "steps",
        .extension = ".steps", .parse = parse
    };
    return &language;
}
