/*
 * modules/loader/internal.h - Shared helpers for module file loading, import
 * resolution, and AST merging.
 */

#ifndef XO_MODULES_LOADER_INTERNAL_H
#define XO_MODULES_LOADER_INTERNAL_H

#include "modules/loader.h"

typedef array_t(module_id_t) module_id_array_t;

[[gnu::format(printf, 2, 3)]]
char *mod_fmt_arena(arena_t *arena, const char *fmt, ...);
bool mod_push_diag(module_graph_t *g, const char *path, diag_t d);
[[gnu::format(printf, 5, 6)]]
void mod_report_at_node(module_graph_t *g, const char *path, const ast_t *ast,
                        node_id_t node_id, const char *fmt, ...);
char *mod_dirname_dup(arena_t *arena, const char *path);
char *mod_realpath_arena(arena_t *arena, const char *path);
bool mod_read_disk_file(arena_t *arena, const char *path, str_t *out);
bool mod_parse_one_file(module_graph_t *g, const char *path, str_t src, mod_file_t *out);
int mod_cmp_cstr_ptr(const void *a, const void *b);
module_id_t mod_find_or_create_module(module_graph_t *g, const char *key,
                                      const char *display_path, const char *dir_path,
                                      bool is_std, bool is_virtual_runtime,
                                      bool is_entry, bool *created_out);
bool mod_load_module_recursive(module_graph_t *g, module_id_t mod_id,
                               module_id_array_t *topo_buf);
bool mod_merge_modules_ast(module_graph_t *g);

#endif
