/*
 * modules/std_embed.h - Embedded xo standard library sources (`std/`).
 *
 * The standard library is versioned with the compiler binary and embedded via
 * C23 `#embed`. Setting `XO_STD_DIR` in the environment overrides lookups with
 * files from disk during compiler development.
 */

#ifndef XO_MODULES_STD_EMBED_H
#define XO_MODULES_STD_EMBED_H

#include <stddef.h>
#include <stdint.h>

#include "base/arena.h"
#include "base/str.h"

/* One embedded stdlib module source file. */
typedef struct std_file_t {
    const char *module_name; /* e.g. "std/io" */
    const char *rel_path;    /* e.g. "std/io/io.xo" */
    const uint8_t *data;
    size_t len;
} std_file_t;

/*
 * Looks up embedded stdlib module `name` (e.g. "std/io", "std/str").
 * When `XO_STD_DIR` is set and contains `<dir>/<subpath>`, reads from disk
 * into `arena` instead. Returns true when found and sets `*src_out` and
 * `*display_path_out`.
 */
bool std_lookup_module(arena_t *arena, str_t name, str_t *src_out, const char **display_path_out);

#endif
