/*
 * modules/loader/resolve.c - Import path extraction, std/local resolution,
 * and recursive module loading.
 */

#include "modules/loader/internal.h"

#include <dirent.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "modules/std_embed.h"

static bool extract_import_path(module_graph_t *g, const ast_t *ast, node_id_t imp_id,
                                str_t *path_out, str_t *bind_out, bool *is_rel_out) {
    node_list_t segs = ast_kids(ast, imp_id);
    if (segs.len == 0) {
        return false;
    }
    size_t total = 0;
    str_t last = {0};
    bool is_rel = false;
    for (uint32_t i = 0; i < segs.len; i++) {
        const ast_node_t *s = ast_get(ast, segs.items[i]);
        if (s == nullptr) {
            return false;
        }
        str_t part = {0};
        if (s->kind == AST_DOT) {
            part = str_from_cstr(".");
            if (i == 0) is_rel = true;
        } else if (s->kind == AST_DOT_DOT) {
            part = str_from_cstr("..");
            if (i == 0) is_rel = true;
        } else if (s->kind == AST_PATH) {
            part = ast_node_text(ast, segs.items[i]);
        } else {
            return false;
        }
        total += part.len + (i > 0 ? 1 : 0);
        last = part;
    }
    char *buf = arena_alloc(g->arena, total + 1);
    if (buf == nullptr) {
        g->oom = true;
        return false;
    }
    size_t off = 0;
    for (uint32_t i = 0; i < segs.len; i++) {
        const ast_node_t *s = ast_get(ast, segs.items[i]);
        str_t part = s->kind == AST_DOT       ? str_from_cstr(".")
                     : s->kind == AST_DOT_DOT ? str_from_cstr("..")
                                              : ast_node_text(ast, segs.items[i]);
        if (i > 0) buf[off++] = '/';
        memcpy(buf + off, part.ptr, part.len);
        off += part.len;
    }
    buf[off] = '\0';
    *path_out = (str_t){.ptr = buf, .len = off};
    *bind_out = last;
    *is_rel_out = is_rel;
    return true;
}

static bool has_xo_ext(const char *name) {
    size_t n = strlen(name);
    return n > 3 && strcmp(name + n - 3, ".xo") == 0;
}

module_id_t mod_find_or_create_module(module_graph_t *g, const char *key,
                                         const char *display_path, const char *dir_path,
                                         bool is_std, bool is_virtual_runtime,
                                         bool is_entry, bool *created_out) {
    void *existing = nullptr;
    if (map_lookup(&g->by_key, str_from_cstr(key), &existing)) {
        if (created_out != nullptr) *created_out = false;
        return (module_id_t)(uintptr_t)existing;
    }
    module_id_t id = (module_id_t)g->modules.len;
    xo_module_t mod = {
        .id = id,
        .key = key,
        .display_path = display_path,
        .dir_path = dir_path,
        .is_std = is_std,
        .is_virtual_runtime = is_virtual_runtime,
        .is_entry = is_entry,
        .file_node = NODE_NONE,
    };
    if (!array_push(g->arena, &g->modules, mod) ||
        !map_put(&g->by_key, str_from_cstr(key), (void *)(uintptr_t)id)) {
        g->oom = true;
        g->ok = false;
        return MODULE_NONE;
    }
    if (created_out != nullptr) *created_out = true;
    return id;
}

static module_id_t resolve_and_load_import(module_graph_t *g, const xo_module_t *importer,
                                           const mod_file_t *imp_file, node_id_t imp_node,
                                           str_t imp_path, str_t bind_name, bool is_rel,
                                           module_id_array_t *topo_buf) {
    /* 1. Privileged virtual `runtime` module. */
    if (str_eq_cstr(imp_path, "runtime")) {
        if (!importer->is_std) {
            mod_report_at_node(g, imp_file->path, &imp_file->ast, imp_node,
                           "importing 'runtime' is only allowed in std sources");
            return MODULE_NONE;
        }
        bool created = false;
        module_id_t rid = mod_find_or_create_module(g, "runtime", "runtime", nullptr,
                                                true, true, false, &created);
        if (rid != MODULE_NONE && created) {
            if (!array_push(g->arena, topo_buf, rid)) {
                g->oom = true;
                return MODULE_NONE;
            }
        }
        return rid;
    }

    /* 2. Embedded standard library (`std/...`). */
    if (!is_rel && imp_path.len > 4 && strncmp(imp_path.ptr, "std/", 4) == 0) {
        str_t std_src = {0};
        const char *std_disp = nullptr;
        if (!std_lookup_module(g->arena, imp_path, &std_src, &std_disp)) {
            mod_report_at_node(g, imp_file->path, &imp_file->ast, imp_node,
                           "unknown standard library module '%.*s'", STR_ARG(imp_path));
            return MODULE_NONE;
        }
        const char *key = mod_fmt_arena(g->arena, "%.*s", STR_ARG(imp_path));
        if (key == nullptr) {
            g->oom = true;
            return MODULE_NONE;
        }
        bool created = false;
        module_id_t sid = mod_find_or_create_module(g, key, std_disp, nullptr,
                                                true, false, false, &created);
        if (sid == MODULE_NONE) {
            return MODULE_NONE;
        }
        if (created) {
            mod_file_t mf = {0};
            (void)mod_parse_one_file(g, std_disp, std_src, &mf);
            if (!array_push(g->arena, &g->modules.items[sid].files, mf)) {
                g->oom = true;
                return MODULE_NONE;
            }
            if (!mod_load_module_recursive(g, sid, topo_buf)) {
                return MODULE_NONE;
            }
        } else if (g->modules.items[sid].loading) {
            mod_report_at_node(g, imp_file->path, &imp_file->ast, imp_node,
                           "cyclic import involving '%s'", key);
            return MODULE_NONE;
        }
        return sid;
    }

    /* 3. Relative file or directory module (`./...` or `../...`). */
    if (!is_rel) {
        mod_report_at_node(g, imp_file->path, &imp_file->ast, imp_node,
                       "cannot resolve import '%.*s' (use './', '../', or 'std/')",
                       STR_ARG(imp_path));
        return MODULE_NONE;
    }
    if (importer->dir_path == nullptr) {
        mod_report_at_node(g, imp_file->path, &imp_file->ast, imp_node,
                       "cannot resolve relative import '%.*s' from embedded module",
                       STR_ARG(imp_path));
        return MODULE_NONE;
    }
    if (bind_name.len == 0 || str_eq_cstr(bind_name, ".") || str_eq_cstr(bind_name, "..")) {
        mod_report_at_node(g, imp_file->path, &imp_file->ast, imp_node,
                       "import path '%.*s' has no module name", STR_ARG(imp_path));
        return MODULE_NONE;
    }

    char *cand_file = mod_fmt_arena(g->arena, "%s/%.*s.xo", importer->dir_path, STR_ARG(imp_path));
    char *cand_dir = mod_fmt_arena(g->arena, "%s/%.*s", importer->dir_path, STR_ARG(imp_path));
    if (cand_file == nullptr || cand_dir == nullptr) {
        g->oom = true;
        return MODULE_NONE;
    }

    struct stat sb;
    if (stat(cand_file, &sb) == 0 && S_ISREG(sb.st_mode)) {
        char *key = mod_realpath_arena(g->arena, cand_file);
        if (key == nullptr) {
            key = cand_file;
        }
        bool created = false;
        module_id_t mid = mod_find_or_create_module(g, key, cand_file,
                                                mod_dirname_dup(g->arena, key),
                                                false, false, false, &created);
        if (mid == MODULE_NONE) return MODULE_NONE;
        if (created) {
            str_t src = {0};
            if (!mod_read_disk_file(g->arena, cand_file, &src)) {
                mod_report_at_node(g, imp_file->path, &imp_file->ast, imp_node,
                               "cannot read imported file '%s': %s", cand_file, strerror(errno));
                return MODULE_NONE;
            }
            mod_file_t mf = {0};
            (void)mod_parse_one_file(g, cand_file, src, &mf);
            if (!array_push(g->arena, &g->modules.items[mid].files, mf)) {
                g->oom = true;
                return MODULE_NONE;
            }
            if (!mod_load_module_recursive(g, mid, topo_buf)) {
                return MODULE_NONE;
            }
        } else if (g->modules.items[mid].loading) {
            mod_report_at_node(g, imp_file->path, &imp_file->ast, imp_node,
                           "cyclic import involving '%s'", cand_file);
            return MODULE_NONE;
        }
        return mid;
    }

    if (stat(cand_dir, &sb) == 0 && S_ISDIR(sb.st_mode)) {
        char *key = mod_realpath_arena(g->arena, cand_dir);
        if (key == nullptr) {
            key = cand_dir;
        }
        bool created = false;
        module_id_t mid = mod_find_or_create_module(g, key, cand_dir, key,
                                                false, false, false, &created);
        if (mid == MODULE_NONE) return MODULE_NONE;
        if (created) {
            DIR *dp = opendir(cand_dir);
            if (dp == nullptr) {
                mod_report_at_node(g, imp_file->path, &imp_file->ast, imp_node,
                               "cannot open module directory '%s': %s", cand_dir, strerror(errno));
                return MODULE_NONE;
            }
            array_t(const char *) names = {0};
            struct dirent *de;
            while ((de = readdir(dp)) != nullptr) {
                if (de->d_name[0] == '.' || !has_xo_ext(de->d_name)) {
                    continue;
                }
                char *dup = arena_strndup(g->arena, de->d_name, strlen(de->d_name));
                if (dup == nullptr || !array_push(g->arena, &names, dup)) {
                    closedir(dp);
                    g->oom = true;
                    return MODULE_NONE;
                }
            }
            closedir(dp);
            if (names.len == 0) {
                mod_report_at_node(g, imp_file->path, &imp_file->ast, imp_node,
                               "module directory '%s' contains no .xo files", cand_dir);
                return MODULE_NONE;
            }
            qsort(names.items, names.len, sizeof names.items[0], mod_cmp_cstr_ptr);
            for (size_t i = 0; i < names.len; i++) {
                char *fpath = mod_fmt_arena(g->arena, "%s/%s", cand_dir, names.items[i]);
                if (fpath == nullptr) {
                    g->oom = true;
                    return MODULE_NONE;
                }
                str_t src = {0};
                if (!mod_read_disk_file(g->arena, fpath, &src)) {
                    mod_report_at_node(g, imp_file->path, &imp_file->ast, imp_node,
                                   "cannot read module file '%s': %s", fpath, strerror(errno));
                    return MODULE_NONE;
                }
                mod_file_t mf = {0};
                (void)mod_parse_one_file(g, fpath, src, &mf);
                if (!array_push(g->arena, &g->modules.items[mid].files, mf)) {
                    g->oom = true;
                    return MODULE_NONE;
                }
            }
            if (!mod_load_module_recursive(g, mid, topo_buf)) {
                return MODULE_NONE;
            }
        } else if (g->modules.items[mid].loading) {
            mod_report_at_node(g, imp_file->path, &imp_file->ast, imp_node,
                           "cyclic import involving '%s'", cand_dir);
            return MODULE_NONE;
        }
        return mid;
    }

    mod_report_at_node(g, imp_file->path, &imp_file->ast, imp_node,
                   "cannot find module '%.*s'", STR_ARG(imp_path));
    return MODULE_NONE;
}

bool mod_load_module_recursive(module_graph_t *g, module_id_t mod_id,
                                  module_id_array_t *topo_buf) {
    g->modules.items[mod_id].loading = true;
    size_t nfiles = g->modules.items[mod_id].files.len;
    for (size_t fi = 0; fi < nfiles; fi++) {
        /* Copy struct because recursive calls may grow `g->modules.items`. */
        mod_file_t mf = g->modules.items[mod_id].files.items[fi];
        if (mf.ast.nodes.len == 0) {
            continue;
        }
        node_list_t stmts = ast_kids(&mf.ast, 0);
        for (uint32_t si = 0; si < stmts.len; si++) {
            node_id_t stmt_id = stmts.items[si];
            const ast_node_t *stmt = ast_get(&mf.ast, stmt_id);
            if (stmt == nullptr || stmt->kind != AST_IMPORT) {
                continue;
            }
            str_t imp_path = {0}, bind_name = {0};
            bool is_rel = false;
            if (!extract_import_path(g, &mf.ast, stmt_id, &imp_path, &bind_name, &is_rel)) {
                if (g->oom) {
                    g->modules.items[mod_id].loading = false;
                    return false;
                }
                continue;
            }
            xo_module_t importer_snap = g->modules.items[mod_id];
            module_id_t tgt = resolve_and_load_import(g, &importer_snap, &mf, stmt_id,
                                                      imp_path, bind_name, is_rel,
                                                      topo_buf);
            xo_import_t imp = {
                .import_node = stmt_id,
                .bind_name = bind_name,
                .target_mod = tgt,
            };
            if (!array_push(g->arena, &g->modules.items[mod_id].imports, imp)) {
                g->oom = true;
                g->modules.items[mod_id].loading = false;
                return false;
            }
        }
    }
    g->modules.items[mod_id].loading = false;
    if (!array_push(g->arena, topo_buf, mod_id)) {
        g->oom = true;
        return false;
    }
    return true;
}

