/*
 * modules/loader.c - Module discovery, cycle checking, and AST bundling.
 */

#include "modules/loader.h"

#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "modules/std_embed.h"
#include "syntax/parser.h"

static char *fmt_arena(arena_t *arena, const char *fmt, ...) {
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int n = vsnprintf(nullptr, 0, fmt, ap);
    va_end(ap);
    if (n < 0) {
        va_end(ap2);
        return nullptr;
    }
    char *buf = arena_alloc(arena, (size_t)n + 1);
    if (buf == nullptr) {
        va_end(ap2);
        return nullptr;
    }
    vsnprintf(buf, (size_t)n + 1, fmt, ap2);
    va_end(ap2);
    return buf;
}

static bool push_diag(module_graph_t *g, const char *path, diag_t d) {
    if (!array_push(g->arena, &g->diags, d)) {
        g->oom = true;
        return false;
    }
    size_t idx = g->diags.len - 1;
    if (idx >= g->diag_paths_cap) {
        size_t new_cap = g->diag_paths_cap == 0 ? 16 : g->diag_paths_cap * 2;
        const char **grown = arena_alloc(g->arena, new_cap * sizeof *grown);
        if (grown == nullptr) {
            g->oom = true;
            return false;
        }
        if (idx > 0 && g->diag_paths != nullptr) {
            memcpy(grown, g->diag_paths, idx * sizeof *grown);
        }
        g->diag_paths = grown;
        g->diag_paths_cap = new_cap;
    }
    g->diag_paths[idx] = path;
    g->ok = false;
    return true;
}

static void report_at_node(module_graph_t *g, const char *path, const ast_t *ast,
                           node_id_t node_id, const char *fmt, ...) {
    const ast_node_t *n = ast_get(ast, node_id);
    const token_t *t = n != nullptr ? ast_token(ast, n->first_token) : nullptr;
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int len = vsnprintf(nullptr, 0, fmt, ap);
    va_end(ap);
    char *msg = nullptr;
    if (len >= 0) {
        msg = arena_alloc(g->arena, (size_t)len + 1);
        if (msg != nullptr) {
            vsnprintf(msg, (size_t)len + 1, fmt, ap2);
        } else {
            g->oom = true;
        }
    }
    va_end(ap2);
    diag_t d = {
        .offset = t != nullptr ? t->offset : 0,
        .line = t != nullptr ? t->line : 1,
        .col = t != nullptr ? (uint32_t)t->col : 1,
        .message = msg != nullptr ? msg : "module error",
    };
    (void)push_diag(g, path, d);
}

static char *dirname_dup(arena_t *arena, const char *path) {
    const char *slash = strrchr(path, '/');
    if (slash == nullptr) {
        return arena_strndup(arena, ".", 1);
    }
    if (slash == path) {
        return arena_strndup(arena, "/", 1);
    }
    return arena_strndup(arena, path, (size_t)(slash - path));
}

static char *realpath_arena(arena_t *arena, const char *path) {
    char *rp = realpath(path, nullptr);
    if (rp == nullptr) {
        return nullptr;
    }
    char *copy = arena_strndup(arena, rp, strlen(rp));
    free(rp);
    return copy;
}

static bool read_disk_file(arena_t *arena, const char *path, str_t *out) {
    FILE *fp = fopen(path, "rb");
    if (fp == nullptr) {
        return false;
    }
    size_t cap = 4096;
    size_t len = 0;
    char *buf = malloc(cap);
    if (buf == nullptr) {
        fclose(fp);
        return false;
    }
    for (;;) {
        if (len == cap) {
            size_t next = cap * 2;
            char *grown = realloc(buf, next);
            if (grown == nullptr) {
                free(buf);
                fclose(fp);
                return false;
            }
            buf = grown;
            cap = next;
        }
        size_t n = fread(buf + len, 1, cap - len, fp);
        len += n;
        if (ferror(fp)) {
            free(buf);
            fclose(fp);
            return false;
        }
        if (feof(fp)) {
            break;
        }
    }
    fclose(fp);
    if (len == 0) {
        free(buf);
        *out = (str_t){.ptr = "", .len = 0};
        return true;
    }
    char *copy = arena_alloc(arena, len);
    if (copy == nullptr) {
        free(buf);
        return false;
    }
    memcpy(copy, buf, len);
    free(buf);
    *out = (str_t){.ptr = copy, .len = len};
    return true;
}

static bool parse_one_file(module_graph_t *g, const char *path, str_t src, mod_file_t *out) {
    diag_array_t local_diags = {0};
    token_array_t toks = lex_file(g->arena, src, &local_diags);
    if (toks.len == 0) {
        g->oom = true;
        g->ok = false;
        return false;
    }
    ast_t ast = parse_tokens(g->arena, src, &toks, &local_diags);
    if (ast.oom) {
        g->oom = true;
        g->ok = false;
        return false;
    }
    for (size_t i = 0; i < local_diags.len; i++) {
        (void)push_diag(g, path, local_diags.items[i]);
    }
    *out = (mod_file_t){
        .path = path,
        .src = src,
        .tokens = toks,
        .ast = ast,
        .merged_file_node = NODE_NONE,
    };
    return local_diags.len == 0;
}

static int cmp_cstr_ptr(const void *a, const void *b) {
    const char *sa = *(const char *const *)a;
    const char *sb = *(const char *const *)b;
    return strcmp(sa, sb);
}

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

typedef array_t(module_id_t) module_id_array_t;

static bool load_module_recursive(module_graph_t *g, module_id_t mod_id,
                                  module_id_array_t *topo_buf);

static module_id_t find_or_create_module(module_graph_t *g, const char *key,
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
            report_at_node(g, imp_file->path, &imp_file->ast, imp_node,
                           "importing 'runtime' is only allowed in std sources");
            return MODULE_NONE;
        }
        bool created = false;
        module_id_t rid = find_or_create_module(g, "runtime", "runtime", nullptr,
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
            report_at_node(g, imp_file->path, &imp_file->ast, imp_node,
                           "unknown standard library module '%.*s'", STR_ARG(imp_path));
            return MODULE_NONE;
        }
        const char *key = fmt_arena(g->arena, "%.*s", STR_ARG(imp_path));
        if (key == nullptr) {
            g->oom = true;
            return MODULE_NONE;
        }
        bool created = false;
        module_id_t sid = find_or_create_module(g, key, std_disp, nullptr,
                                                true, false, false, &created);
        if (sid == MODULE_NONE) {
            return MODULE_NONE;
        }
        if (created) {
            mod_file_t mf = {0};
            (void)parse_one_file(g, std_disp, std_src, &mf);
            if (!array_push(g->arena, &g->modules.items[sid].files, mf)) {
                g->oom = true;
                return MODULE_NONE;
            }
            if (!load_module_recursive(g, sid, topo_buf)) {
                return MODULE_NONE;
            }
        } else if (g->modules.items[sid].loading) {
            report_at_node(g, imp_file->path, &imp_file->ast, imp_node,
                           "cyclic import involving '%s'", key);
            return MODULE_NONE;
        }
        return sid;
    }

    /* 3. Relative file or directory module (`./...` or `../...`). */
    if (!is_rel) {
        report_at_node(g, imp_file->path, &imp_file->ast, imp_node,
                       "cannot resolve import '%.*s' (use './', '../', or 'std/')",
                       STR_ARG(imp_path));
        return MODULE_NONE;
    }
    if (importer->dir_path == nullptr) {
        report_at_node(g, imp_file->path, &imp_file->ast, imp_node,
                       "cannot resolve relative import '%.*s' from embedded module",
                       STR_ARG(imp_path));
        return MODULE_NONE;
    }
    if (bind_name.len == 0 || str_eq_cstr(bind_name, ".") || str_eq_cstr(bind_name, "..")) {
        report_at_node(g, imp_file->path, &imp_file->ast, imp_node,
                       "import path '%.*s' has no module name", STR_ARG(imp_path));
        return MODULE_NONE;
    }

    char *cand_file = fmt_arena(g->arena, "%s/%.*s.xo", importer->dir_path, STR_ARG(imp_path));
    char *cand_dir = fmt_arena(g->arena, "%s/%.*s", importer->dir_path, STR_ARG(imp_path));
    if (cand_file == nullptr || cand_dir == nullptr) {
        g->oom = true;
        return MODULE_NONE;
    }

    struct stat sb;
    if (stat(cand_file, &sb) == 0 && S_ISREG(sb.st_mode)) {
        char *key = realpath_arena(g->arena, cand_file);
        if (key == nullptr) {
            key = cand_file;
        }
        bool created = false;
        module_id_t mid = find_or_create_module(g, key, cand_file,
                                                dirname_dup(g->arena, key),
                                                false, false, false, &created);
        if (mid == MODULE_NONE) return MODULE_NONE;
        if (created) {
            str_t src = {0};
            if (!read_disk_file(g->arena, cand_file, &src)) {
                report_at_node(g, imp_file->path, &imp_file->ast, imp_node,
                               "cannot read imported file '%s': %s", cand_file, strerror(errno));
                return MODULE_NONE;
            }
            mod_file_t mf = {0};
            (void)parse_one_file(g, cand_file, src, &mf);
            if (!array_push(g->arena, &g->modules.items[mid].files, mf)) {
                g->oom = true;
                return MODULE_NONE;
            }
            if (!load_module_recursive(g, mid, topo_buf)) {
                return MODULE_NONE;
            }
        } else if (g->modules.items[mid].loading) {
            report_at_node(g, imp_file->path, &imp_file->ast, imp_node,
                           "cyclic import involving '%s'", cand_file);
            return MODULE_NONE;
        }
        return mid;
    }

    if (stat(cand_dir, &sb) == 0 && S_ISDIR(sb.st_mode)) {
        char *key = realpath_arena(g->arena, cand_dir);
        if (key == nullptr) {
            key = cand_dir;
        }
        bool created = false;
        module_id_t mid = find_or_create_module(g, key, cand_dir, key,
                                                false, false, false, &created);
        if (mid == MODULE_NONE) return MODULE_NONE;
        if (created) {
            DIR *dp = opendir(cand_dir);
            if (dp == nullptr) {
                report_at_node(g, imp_file->path, &imp_file->ast, imp_node,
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
                report_at_node(g, imp_file->path, &imp_file->ast, imp_node,
                               "module directory '%s' contains no .xo files", cand_dir);
                return MODULE_NONE;
            }
            qsort(names.items, names.len, sizeof names.items[0], cmp_cstr_ptr);
            for (size_t i = 0; i < names.len; i++) {
                char *fpath = fmt_arena(g->arena, "%s/%s", cand_dir, names.items[i]);
                if (fpath == nullptr) {
                    g->oom = true;
                    return MODULE_NONE;
                }
                str_t src = {0};
                if (!read_disk_file(g->arena, fpath, &src)) {
                    report_at_node(g, imp_file->path, &imp_file->ast, imp_node,
                                   "cannot read module file '%s': %s", fpath, strerror(errno));
                    return MODULE_NONE;
                }
                mod_file_t mf = {0};
                (void)parse_one_file(g, fpath, src, &mf);
                if (!array_push(g->arena, &g->modules.items[mid].files, mf)) {
                    g->oom = true;
                    return MODULE_NONE;
                }
            }
            if (!load_module_recursive(g, mid, topo_buf)) {
                return MODULE_NONE;
            }
        } else if (g->modules.items[mid].loading) {
            report_at_node(g, imp_file->path, &imp_file->ast, imp_node,
                           "cyclic import involving '%s'", cand_dir);
            return MODULE_NONE;
        }
        return mid;
    }

    report_at_node(g, imp_file->path, &imp_file->ast, imp_node,
                   "cannot find module '%.*s'", STR_ARG(imp_path));
    return MODULE_NONE;
}

static bool load_module_recursive(module_graph_t *g, module_id_t mod_id,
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

static bool has_any_import(const ast_t *ast) {
    if (ast->nodes.len == 0) {
        return false;
    }
    node_list_t stmts = ast_kids(ast, 0);
    for (uint32_t i = 0; i < stmts.len; i++) {
        const ast_node_t *s = ast_get(ast, stmts.items[i]);
        if (s != nullptr && s->kind == AST_IMPORT) {
            return true;
        }
    }
    return false;
}

static bool merge_modules_ast(module_graph_t *g) {
    /* First compute exact sizes across all non-virtual files. */
    size_t total_src = 0;
    size_t total_toks = 0;
    size_t total_nodes = 0;
    size_t total_kids = 1; /* kids[0] == 0 */
    size_t extra_dir_nodes = 0;
    size_t extra_dir_kids = 0;

    for (size_t mi = 0; mi < g->modules.len; mi++) {
        const xo_module_t *m = &g->modules.items[mi];
        if (m->is_virtual_runtime) continue;
        size_t dir_stmts = 0;
        for (size_t fi = 0; fi < m->files.len; fi++) {
            const mod_file_t *mf = &m->files.items[fi];
            total_src += mf->src.len + 1; /* '\n' separator */
            total_toks += mf->tokens.len > 0 ? mf->tokens.len - 1 : 0; /* omit per-file EOF */
            total_nodes += mf->ast.nodes.len;
            total_kids += mf->ast.nkids > 0 ? mf->ast.nkids - 1 : 0;
            if (m->files.len > 1 && mf->ast.nodes.len > 0) {
                dir_stmts += ast_kids(&mf->ast, 0).len;
            }
        }
        if (m->files.len > 1) {
            extra_dir_nodes += 1;
            extra_dir_kids += 1 + dir_stmts;
        }
    }

    total_toks += 1; /* final EOF */
    total_nodes += extra_dir_nodes;
    total_kids += extra_dir_kids;

    char *src_buf = arena_alloc(g->arena, total_src > 0 ? total_src : 1);
    token_t *tok_buf = arena_alloc(g->arena, total_toks * sizeof *tok_buf);
    ast_node_t *node_buf = arena_alloc(g->arena, total_nodes * sizeof *node_buf);
    node_id_t *kid_buf = arena_alloc(g->arena, total_kids * sizeof *kid_buf);
    if (src_buf == nullptr || tok_buf == nullptr || node_buf == nullptr || kid_buf == nullptr) {
        g->oom = true;
        g->ok = false;
        return false;
    }
    kid_buf[0] = 0;

    uint32_t src_off = 0;
    uint32_t tok_off = 0;
    uint32_t node_off = 0;
    uint32_t kid_off = 1;

    /* Map import_node in each module by shifting with its owning file's node_base. */
    for (size_t mi = 0; mi < g->modules.len; mi++) {
        xo_module_t *m = &g->modules.items[mi];
        if (m->is_virtual_runtime) continue;

        /* Track import node base offset per file (matching source order). */
        uint32_t imp_idx = 0;
        for (size_t fi = 0; fi < m->files.len; fi++) {
            mod_file_t *mf = &m->files.items[fi];
            uint32_t file_src_base = src_off;
            uint32_t file_tok_base = tok_off;
            uint32_t file_node_base = node_off;
            uint32_t file_kid_base = kid_off;
            mf->src_base = file_src_base;

            if (mf->src.len > 0) {
                memcpy(src_buf + src_off, mf->src.ptr, mf->src.len);
                src_off += (uint32_t)mf->src.len;
            }
            src_buf[src_off++] = '\n';

            uint32_t ntok = mf->tokens.len > 0 ? (uint32_t)(mf->tokens.len - 1) : 0;
            for (uint32_t ti = 0; ti < ntok; ti++) {
                token_t t = mf->tokens.items[ti];
                t.offset += file_src_base;
                tok_buf[tok_off++] = t;
            }

            /* Copy kids (skipping index 0 sentinel). */
            uint32_t nk = mf->ast.nkids > 1 ? mf->ast.nkids - 1 : 0;
            uint32_t ki = 1;
            while (ki < mf->ast.nkids) {
                uint32_t cnt = mf->ast.kids[ki];
                kid_buf[kid_off + ki - 1] = cnt;
                for (uint32_t j = 0; j < cnt; j++) {
                    kid_buf[kid_off + ki + j] = mf->ast.kids[ki + 1 + j] + file_node_base;
                }
                ki += 1 + cnt;
            }
            kid_off += nk;

            /* Copy nodes and remap token/node/kid indices. */
            for (size_t ni = 0; ni < mf->ast.nodes.len; ni++) {
                ast_node_t nd = mf->ast.nodes.items[ni];
                nd.first_token += file_tok_base;
                nd.last_token += file_tok_base;
                if (nd.aux_token != UINT32_MAX) {
                    nd.aux_token += file_tok_base;
                }
                if (nd.a != NODE_NONE) nd.a += file_node_base;
                if (nd.b != NODE_NONE) nd.b += file_node_base;
                if (nd.c != NODE_NONE) nd.c += file_node_base;
                if (nd.kids != 0) {
                    nd.kids += (file_kid_base - 1);
                }
                node_buf[node_off++] = nd;
            }

            mf->merged_file_node = file_node_base;
            if (m->files.len == 1) {
                m->file_node = file_node_base;
            }

            /* Shift any imports belonging to this file. */
            if (mf->ast.nodes.len > 0) {
                node_list_t stmts = ast_kids(&mf->ast, 0);
                for (uint32_t si = 0; si < stmts.len; si++) {
                    const ast_node_t *st = ast_get(&mf->ast, stmts.items[si]);
                    if (st != nullptr && st->kind == AST_IMPORT && imp_idx < m->imports.len) {
                        m->imports.items[imp_idx].import_node += file_node_base;
                        imp_idx++;
                    }
                }
            }

            mod_src_span_t sp = {
                .src_lo = file_src_base,
                .src_hi = src_off,
                .node_lo = file_node_base,
                .node_hi = node_off,
                .path = mf->path,
                .mod_id = m->id,
            };
            if (!array_push(g->arena, &g->file_spans, sp)) {
                g->oom = true;
                g->ok = false;
                return false;
            }
        }

        if (m->files.len > 1) {
            /* Synthesize one AST_FILE combining sorted directory files' statements. */
            uint32_t merged_kids_start = kid_off;
            uint32_t total_stmts = 0;
            for (size_t fi = 0; fi < m->files.len; fi++) {
                const ast_node_t *root = &node_buf[m->files.items[fi].merged_file_node];
                if (root->kids != 0) {
                    total_stmts += kid_buf[root->kids];
                }
            }
            kid_buf[kid_off++] = total_stmts;
            for (size_t fi = 0; fi < m->files.len; fi++) {
                const ast_node_t *root = &node_buf[m->files.items[fi].merged_file_node];
                if (root->kids != 0) {
                    uint32_t cnt = kid_buf[root->kids];
                    for (uint32_t j = 0; j < cnt; j++) {
                        kid_buf[kid_off++] = kid_buf[root->kids + 1 + j];
                    }
                }
            }
            ast_node_t dir_root = {
                .kind = AST_FILE,
                .op = TOK_EOF,
                .first_token = node_buf[m->files.items[0].merged_file_node].first_token,
                .last_token = node_buf[m->files.items[m->files.len - 1].merged_file_node].last_token,
                .aux_token = UINT32_MAX,
                .a = NODE_NONE,
                .b = NODE_NONE,
                .c = NODE_NONE,
                .kids = merged_kids_start,
            };
            m->file_node = node_off;
            node_buf[node_off++] = dir_root;
        }
    }

    /* Final EOF token. */
    tok_buf[tok_off++] = (token_t){
        .offset = src_off,
        .len = 0,
        .line = 1,
        .col = 1,
        .kind = TOK_EOF,
    };

    g->ast = (ast_t){
        .arena = g->arena,
        .nodes = {.items = node_buf, .len = node_off, .cap = node_off},
        .kids = kid_buf,
        .nkids = kid_off,
        .tokens = tok_buf,
        .ntokens = tok_off,
        .src = {.ptr = src_buf, .len = src_off},
        .oom = false,
    };
    return true;
}

module_graph_t loader_load(arena_t *arena, const char *entry_path, str_t entry_src,
                           const char *command) {
    (void)command;
    module_graph_t g = {.arena = arena, .ok = true};
    if (arena == nullptr || entry_path == nullptr) {
        g.oom = true;
        g.ok = false;
        return g;
    }
    map_init(&g.by_key, arena);

    char *entry_key = realpath_arena(arena, entry_path);
    if (entry_key == nullptr) {
        entry_key = arena_strndup(arena, entry_path, strlen(entry_path));
    }
    char *entry_dir = dirname_dup(arena, entry_key != nullptr ? entry_key : entry_path);
    if (entry_key == nullptr || entry_dir == nullptr) {
        g.oom = true;
        g.ok = false;
        return g;
    }

    module_id_t eid = find_or_create_module(&g, entry_key, entry_path, entry_dir,
                                            false, false, true, nullptr);
    if (eid != 0) {
        g.oom = true;
        g.ok = false;
        return g;
    }

    mod_file_t entry_file = {0};
    (void)parse_one_file(&g, entry_path, entry_src, &entry_file);
    if (g.oom) {
        return g;
    }
    if (!array_push(arena, &g.modules.items[0].files, entry_file)) {
        g.oom = true;
        g.ok = false;
        return g;
    }

    /* Fast path: no imports in entry file -> zero AST merging overhead. */
    if (!has_any_import(&entry_file.ast)) {
        g.modules.items[0].file_node = 0;
        g.ast = entry_file.ast;
        g.topo_order = arena_alloc(arena, sizeof(module_id_t));
        if (g.topo_order == nullptr) {
            g.oom = true;
            g.ok = false;
            return g;
        }
        g.topo_order[0] = 0;
        g.ntopo = 1;
        mod_src_span_t sp = {
            .src_lo = 0,
            .src_hi = (uint32_t)entry_src.len,
            .node_lo = 0,
            .node_hi = (uint32_t)entry_file.ast.nodes.len,
            .path = entry_path,
            .mod_id = 0,
        };
        (void)array_push(arena, &g.file_spans, sp);
        return g;
    }

    module_id_array_t topo_buf = {0};
    (void)load_module_recursive(&g, 0, &topo_buf);
    if (g.oom) {
        return g;
    }

    g.topo_order = topo_buf.items;
    g.ntopo = (uint32_t)topo_buf.len;

    (void)merge_modules_ast(&g);
    return g;
}

const char *module_path_for_offset(const module_graph_t *graph, size_t offset,
                                   const char *fallback) {
    if (graph == nullptr) {
        return fallback;
    }
    for (size_t i = 0; i < graph->file_spans.len; i++) {
        const mod_src_span_t *sp = &graph->file_spans.items[i];
        if (offset >= sp->src_lo && offset < sp->src_hi) {
            return sp->path;
        }
    }
    return fallback;
}

const char *module_path_for_node(const module_graph_t *graph, node_id_t id,
                                 const char *fallback) {
    if (graph == nullptr) {
        return fallback;
    }
    for (size_t i = 0; i < graph->file_spans.len; i++) {
        const mod_src_span_t *sp = &graph->file_spans.items[i];
        if (id >= sp->node_lo && id < sp->node_hi) {
            return sp->path;
        }
    }
    return fallback;
}

const char *module_path_for_diag(const module_graph_t *graph, const diag_t *d,
                                 const char *fallback) {
    if (graph == nullptr || d == nullptr) {
        return fallback;
    }
    return module_path_for_offset(graph, d->offset, fallback);
}
