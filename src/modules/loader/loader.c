/*
 * modules/loader/loader.c - Multi-file AST merging, public loader entry
 * point, and offset/node/diag path lookup.
 */

#include "modules/loader/internal.h"

#include <stdlib.h>
#include <string.h>

#include "modules/std_embed.h"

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

bool mod_merge_modules_ast(module_graph_t *g) {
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
                /* For a tuple projection it is the index, not a token. */
                if (nd.aux_token != UINT32_MAX && nd.kind != AST_TUPLE_INDEX) {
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

    char *entry_key = mod_realpath_arena(arena, entry_path);
    if (entry_key == nullptr) {
        entry_key = arena_strndup(arena, entry_path, strlen(entry_path));
    }
    char *entry_dir = mod_dirname_dup(arena, entry_key != nullptr ? entry_key : entry_path);
    if (entry_key == nullptr || entry_dir == nullptr) {
        g.oom = true;
        g.ok = false;
        return g;
    }

    module_id_t eid = mod_find_or_create_module(&g, entry_key, entry_path, entry_dir,
                                            false, false, true, nullptr);
    if (eid != 0) {
        g.oom = true;
        g.ok = false;
        return g;
    }

    mod_file_t entry_file = {0};
    (void)mod_parse_one_file(&g, entry_path, entry_src, &entry_file);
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
    (void)mod_load_module_recursive(&g, 0, &topo_buf);
    if (g.oom) {
        return g;
    }

    g.topo_order = topo_buf.items;
    g.ntopo = (uint32_t)topo_buf.len;

    (void)mod_merge_modules_ast(&g);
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
