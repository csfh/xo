/*
 * modules/loader.h - Module discovery, cycle checking, and AST bundling.
 *
 * Overview
 * --------
 * loader_load() reads, lexes, and parses an entry `.xo` file together with all
 * modules reachable through `/` import statements (`std/io`, `std/str`,
 * `./path`, `../path`, directory modules of sorted `*.xo` files, and the
 * privileged virtual `runtime` module allowed only inside embedded stdlib
 * sources).
 *
 * When the entry file has no imports, the loader keeps its `ast_t` unchanged.
 * Otherwise it merges every source file's tokens, nodes, child lists, and
 * source bytes into one flat `ast_t` with:
 *   - the entry module's `AST_FILE` always at node id 0 (preserving `<main>` =
 *     fn 0 = `xo.0` across the checker, IR, BLAKE3 cache, and LLVM backend);
 *   - every token's original `line` and `col` preserved verbatim;
 *   - `file_spans[]` mapping any node id or source byte offset back to its
 *     originating file path for multi-file diagnostics and notes.
 */

#ifndef XO_MODULES_LOADER_H
#define XO_MODULES_LOADER_H

#include <stdint.h>

#include "base/arena.h"
#include "base/array.h"
#include "base/map.h"
#include "base/str.h"
#include "syntax/ast.h"
#include "syntax/lexer.h"

typedef uint32_t module_id_t;
constexpr module_id_t MODULE_NONE = UINT32_MAX;

/* One imported edge inside a module's file scope. */
typedef struct xo_import_t {
    node_id_t import_node;  /* AST_IMPORT node id in the merged ast_t */
    str_t bind_name;        /* last path segment bound in the importer */
    module_id_t target_mod; /* target module id, or MODULE_NONE on error */
} xo_import_t;

typedef array_t(xo_import_t) xo_import_array_t;

/* One source file's range inside the merged `ast_t` (for diagnostics). */
typedef struct mod_src_span_t {
    uint32_t src_lo;
    uint32_t src_hi;
    uint32_t node_lo;
    uint32_t node_hi;
    const char *path;
    module_id_t mod_id;
} mod_src_span_t;

typedef array_t(mod_src_span_t) mod_src_span_array_t;

/* One parsed source file inside a module (a directory module has >= 1). */
typedef struct mod_file_t {
    const char *path;
    str_t src;
    token_array_t tokens;
    ast_t ast;
    node_id_t merged_file_node;
    uint32_t src_base;
} mod_file_t;

typedef array_t(mod_file_t) mod_file_array_t;

/* One loaded module in `module_graph_t`. */
typedef struct xo_module_t {
    module_id_t id;
    const char *key;          /* canonical key: "std/io", "runtime", or realpath */
    const char *display_path; /* human-readable path for diagnostics */
    const char *dir_path;     /* directory used to resolve relative imports, or NULL */
    bool is_std;              /* true for embedded stdlib modules (may `/ runtime`) */
    bool is_virtual_runtime;  /* true only for the virtual `runtime` module */
    bool is_entry;            /* true for module 0 (the user entry file) */
    bool loading;             /* cycle detection flag during DFS */

    /* Parsed source files (sorted by filename for directory modules). */
    mod_file_array_t files;

    /* Root AST_FILE node id in merged `ast` (0 for entry module). */
    node_id_t file_node;

    /* Resolved imports for this module. */
    xo_import_array_t imports;
} xo_module_t;

typedef array_t(xo_module_t) xo_module_array_t;

/*
 * Loaded module graph plus the merged `ast_t` passed to `check_modules()`.
 * `modules.items[0]` is always the entry module.
 * `topo_order[]` lists non-entry modules in dependency-first order (so every
 * imported module precedes its importers), ending with module 0 (entry).
 */
typedef struct module_graph_t {
    arena_t *arena;
    xo_module_array_t modules;
    map_t by_key;

    /* Topological order of module ids (entry module 0 is always last). */
    module_id_t *topo_order;
    uint32_t ntopo;

    /* Per-file source spans inside merged `ast` (for diagnostic paths). */
    mod_src_span_array_t file_spans;

    /* Merged AST covering all loaded modules (entry file's AST_FILE at node 0). */
    ast_t ast;

    /* Diagnostics emitted while loading/lexing/parsing imported modules. */
    diag_array_t diags;

    /* Corresponding file path for each entry in `diags`. */
    const char **diag_paths;
    size_t diag_paths_cap;

    bool ok;
    bool oom;
    bool read_error; /* true if opening/reading the entry file failed */
    const char *error;
} module_graph_t;

/*
 * Loads, lexes, parses, and bundles `entry_path` and all transitively imported
 * modules into a `module_graph_t`.
 *
 * `entry_src` is the already-read source of `entry_path` (so stdin/pipes work
 * for the entry file). Set `command` to the CLI subcommand name for error text.
 */
[[nodiscard]] module_graph_t loader_load(arena_t *arena, const char *entry_path, str_t entry_src,
                                         const char *command);

/* Maps a byte offset inside `graph->ast.src` to the originating source path. */
const char *module_path_for_offset(const module_graph_t *graph, size_t offset,
                                   const char *fallback);

/* Maps a node id inside `graph->ast` to the originating source path. */
const char *module_path_for_node(const module_graph_t *graph, node_id_t id,
                                 const char *fallback);

/* Maps a diagnostic's byte offset in `graph->ast.src` to its source path. */
const char *module_path_for_diag(const module_graph_t *graph, const diag_t *d,
                                 const char *fallback);

#endif
