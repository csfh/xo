/*
 * modules/loader/io.c - Arena formatting, diagnostics, path helpers, disk
 * reading, and single-file parsing for module loading.
 */

#include "modules/loader/internal.h"
#include "syntax/parser.h"

#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

char *mod_fmt_arena(arena_t *arena, const char *fmt, ...) {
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

bool mod_push_diag(module_graph_t *g, const char *path, diag_t d) {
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

void mod_report_at_node(module_graph_t *g, const char *path, const ast_t *ast,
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
    (void)mod_push_diag(g, path, d);
}

char *mod_dirname_dup(arena_t *arena, const char *path) {
    const char *slash = strrchr(path, '/');
    if (slash == nullptr) {
        return arena_strndup(arena, ".", 1);
    }
    if (slash == path) {
        return arena_strndup(arena, "/", 1);
    }
    return arena_strndup(arena, path, (size_t)(slash - path));
}

char *mod_realpath_arena(arena_t *arena, const char *path) {
    char *rp = realpath(path, nullptr);
    if (rp == nullptr) {
        return nullptr;
    }
    char *copy = arena_strndup(arena, rp, strlen(rp));
    free(rp);
    return copy;
}

bool mod_read_disk_file(arena_t *arena, const char *path, str_t *out) {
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

bool mod_parse_one_file(module_graph_t *g, const char *path, str_t src, mod_file_t *out) {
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
        (void)mod_push_diag(g, path, local_diags.items[i]);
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

int mod_cmp_cstr_ptr(const void *a, const void *b) {
    const char *sa = *(const char *const *)a;
    const char *sb = *(const char *const *)b;
    return strcmp(sa, sb);
}

