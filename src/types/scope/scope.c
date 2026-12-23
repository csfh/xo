/*
 * types/scope/scope.c - Function predeclaration, module imports/exports,
 * and resolve entry points.
 */

#include "types/scope/internal.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "base/map.h"
#include "modules/loader.h"
#include "syntax/parser.h"
#include "types/types.h"

/*
 * Declares every `$ name = (...) { ... }` and `# NAME = (...) { ... }` of
 * `block` in the current scope before any of its statements is resolved,
 * so functions can call themselves and each other. A name the namespace
 * already binds, or that an earlier statement of the block binds, is left
 * for the normal path, which reports the redeclaration where it is written.
 */
void sc_predeclare_functions(resolver_t *r, node_id_t block) {
    map_t earlier;
    map_init(&earlier, r->arena);
    node_list_t stmts = ast_kids(r->ast, block);
    for (uint32_t i = 0; i < stmts.len && !r->out->oom; i++) {
        const ast_node_t *stmt = ast_get(r->ast, stmts.items[i]);
        if (stmt == nullptr) {
            continue;
        }
        if (stmt->kind == AST_EFFECT || stmt->kind == AST_SPAWN || stmt->kind == AST_JOIN) {
            str_t name = stmt->a != NODE_NONE ? sc_ident_name(r->ast, stmt->a) : (str_t){0};
            if (name.ptr != nullptr && !map_put(&earlier, name, nullptr)) {
                sc_set_oom(r);
            }
            continue;
        }
        if (stmt->kind != AST_DOLLAR_BIND && stmt->kind != AST_TILDE_BIND &&
            stmt->kind != AST_HASH_BIND) {
            continue;
        }
        node_list_t items = ast_kids(r->ast, stmts.items[i]);
        r->scope->cur = i;
        /* Item by item: in `$ a = 1, a = () {}` the first `a` is the earlier one. */
        for (uint32_t j = 0; j < items.len; j++) {
            node_id_t id = items.items[j];
            const ast_node_t *item = ast_get(r->ast, id);
            str_t name = item != nullptr && item->kind == AST_BIND_ITEM
                             ? sc_ident_name(r->ast, item->a)
                             : (str_t){0};
            if (name.ptr == nullptr) {
                continue;
            }
            const ast_node_t *init = ast_get(r->ast, item->b);
            if (stmt->kind != AST_TILDE_BIND && init != nullptr && init->kind == AST_FUNCTION &&
                !map_has(&earlier, name) && !sc_in_namespace(r, name, nullptr)) {
                bind_kind_t kind = stmt->kind == AST_HASH_BIND ? BIND_HASH : BIND_DOLLAR;
                bool shadow = false;
                if (sc_declare_sym(r, item->a, id, kind, item->b, &shadow) != SYMBOL_NONE) {
                    r->predeclared[id] = PREDECLARED | (shadow ? PREDECLARED_SHADOW : 0);
                }
            }
            if (!map_put(&earlier, name, nullptr)) {
                sc_set_oom(r);
            }
        }
    }
    r->scope->cur = 0;
}

/* A function's name for messages, `'f'`, or `this function`; in the arena, so it is never cut. */
const char *sc_fn_label(resolver_t *r, const fn_info_t *info) {
    if (info->name.len == 0) {
        return "this function";
    }
    char *label = arena_alloc(r->arena, info->name.len + 3);
    if (label == nullptr) {
        sc_set_oom(r);
        return "this function";
    }
    label[0] = '\'';
    memcpy(label + 1, info->name.ptr, info->name.len);
    label[info->name.len + 1] = '\'';
    label[info->name.len + 2] = '\0';
    return label;
}

/* Allocates `count` elements of `size` bytes, each byte set to `fill`. */
void *sc_alloc_filled(arena_t *arena, size_t count, size_t size, int fill) {
    if (count == 0 || count > SIZE_MAX / size) {
        return nullptr;
    }
    void *items = arena_alloc(arena, count * size);
    if (items != nullptr) {
        memset(items, fill, count * size);
    }
    return items;
}

static void declare_module_imports(resolver_t *r, const xo_module_t *mod) {
    for (size_t i = 0; i < mod->imports.len && !r->out->oom; i++) {
        const xo_import_t *imp = &mod->imports.items[i];
        if (imp->target_mod == MODULE_NONE || imp->bind_name.len == 0) {
            continue;
        }
        if (map_has(&r->scope->names, imp->bind_name)) {
            REPORT(r, imp->import_node, "module name '%.*s' is already declared",
                   STR_ARG(imp->bind_name));
            continue;
        }
        if (r->out->symbols.len >= (size_t)SYMBOL_NONE) {
            sc_set_oom(r);
            return;
        }
        symbol_id_t id = (symbol_id_t)r->out->symbols.len;
        symbol_t symbol = {
            .name = imp->bind_name,
            .decl = imp->import_node,
            .fn = 0,
            .fn_value = NODE_NONE,
            .slot = LOCAL_SLOT_NONE,
            .kind = BIND_MODULE,
            .mod_id = imp->target_mod,
            .global = true,
        };
        if (!array_push(r->arena, &r->out->symbols, symbol) ||
            !map_put(&r->scope->names, imp->bind_name, (void *)(uintptr_t)id)) {
            sc_set_oom(r);
            return;
        }
    }
}

static void collect_module_exports(resolver_t *r, const xo_module_t *mod) {
    node_list_t stmts = ast_kids(r->ast, mod->file_node);
    for (uint32_t i = 0; i < stmts.len && !r->out->oom; i++) {
        node_id_t sid = stmts.items[i];
        const ast_node_t *st = ast_get(r->ast, sid);
        if (st == nullptr || st->kind != AST_EXPORT) {
            continue;
        }
        node_list_t names = ast_kids(r->ast, sid);
        for (uint32_t j = 0; j < names.len && !r->out->oom; j++) {
            node_id_t nid = names.items[j];
            str_t name = sc_ident_name(r->ast, nid);
            if (name.len == 0) continue;
            if (map_has(&r->mod_exports[mod->id], name)) {
                REPORT(r, nid, "duplicate export '%.*s'", STR_ARG(name));
                continue;
            }
            mod_export_t *exp = arena_alloc_zeroed(r->arena, sizeof *exp);
            if (exp == nullptr) {
                sc_set_oom(r);
                return;
            }
            shape_id_t sh = sc_find_shape_in_mod(r, name);
            if (sh != SHAPE_NONE) {
                exp->is_shape = true;
                exp->shape = sh;
            } else {
                void *raw = nullptr;
                if (!map_lookup(&r->scope->names, name, &raw)) {
                    REPORT(r, nid, "cannot export undefined name '%.*s'", STR_ARG(name));
                    continue;
                }
                symbol_id_t sym_id = (symbol_id_t)(uintptr_t)raw;
                if (r->out->symbols.items[sym_id].kind == BIND_MODULE) {
                    REPORT(r, nid, "cannot re-export module '%.*s'", STR_ARG(name));
                    continue;
                }
                exp->is_shape = false;
                exp->sym = sym_id;
            }
            if (!map_put(&r->mod_exports[mod->id], name, exp)) {
                sc_set_oom(r);
                return;
            }
        }
    }
}

/*
 * Threads captures of any referenced sibling/nested predeclared function `B`
 * into its referencing function `A` whenever `B`'s captured root binding is
 * owned by a strict lexical ancestor of `A`. Repeats to a fixpoint so chains
 * of helper functions (or mutually recursive nested functions) all receive
 * every transitive capture in deterministic order.
 */
void sc_propagate_fn_captures(resolver_t *r) {
    bool changed = true;
    while (changed && !r->out->oom) {
        changed = false;
        for (size_t ri = 0; ri < r->fn_refs.len && !r->out->oom; ri++) {
            node_id_t caller_fn = r->fn_refs.items[ri].caller_fn;
            node_id_t callee_fn = r->fn_refs.items[ri].callee_fn;
            if (caller_fn == 0 || caller_fn == callee_fn || caller_fn == NODE_NONE ||
                callee_fn == NODE_NONE) {
                continue;
            }
            uint32_t caller_idx = r->out->fn_index[caller_fn];
            uint32_t callee_idx = r->out->fn_index[callee_fn];
            if (caller_idx == UINT32_MAX || callee_idx == UINT32_MAX) {
                continue;
            }
            size_t ncaps = r->out->fns.items[callee_idx].captures.len;
            for (size_t ci = 0; ci < ncaps && !r->out->oom; ci++) {
                symbol_id_t root_sym = r->out->fns.items[callee_idx].captures.items[ci].root_sym;
                node_id_t owner_fn = r->out->symbols.items[root_sym].fn;
                /* Check whether owner_fn is a strict ancestor of caller_fn and collect chain. */
                uint32_t chain_buf[64];
                uint32_t *chain = chain_buf;
                size_t depth = 0;
                size_t cap = 64;
                bool found_owner = false;
                for (node_id_t cur = caller_fn; cur != NODE_NONE;) {
                    if (cur == owner_fn) {
                        found_owner = depth > 0;
                        break;
                    }
                    uint32_t fi = r->out->fn_index[cur];
                    if (fi == UINT32_MAX) {
                        break;
                    }
                    if (depth == cap) {
                        size_t next = cap * 2;
                        uint32_t *grown = arena_alloc(r->arena, next * sizeof *grown);
                        if (grown == nullptr) {
                            sc_set_oom(r);
                            return;
                        }
                        memcpy(grown, chain, depth * sizeof *grown);
                        chain = grown;
                        cap = next;
                    }
                    chain[depth++] = fi;
                    cur = r->out->fns.items[fi].parent_fn;
                }
                if (!found_owner) {
                    continue;
                }
                symbol_id_t cur_sym = root_sym;
                for (size_t k = depth; k-- > 0;) {
                    uint32_t fi = chain[k];
                    fn_info_t *frame = &r->out->fns.items[fi];
                    symbol_id_t existing = SYMBOL_NONE;
                    for (size_t c = 0; c < frame->captures.len; c++) {
                        if (frame->captures.items[c].outer_sym == cur_sym) {
                            existing = frame->captures.items[c].local_sym;
                            break;
                        }
                    }
                    if (existing != SYMBOL_NONE) {
                        cur_sym = existing;
                        continue;
                    }
                    if (r->out->symbols.len >= (size_t)SYMBOL_NONE) {
                        sc_set_oom(r);
                        return;
                    }
                    symbol_id_t new_sym = (symbol_id_t)r->out->symbols.len;
                    uint32_t slot_idx = frame->nslots++;
                    str_t cname = r->out->symbols.items[root_sym].name;
                    node_id_t cdecl = r->out->symbols.items[root_sym].decl;
                    symbol_t cap_sym = {
                        .name = cname,
                        .decl = cdecl,
                        .fn = frame->node,
                        .fn_value = NODE_NONE,
                        .slot = {.scope = frame->body_scope, .index = slot_idx},
                        .kind = BIND_DOLLAR,
                        .mod_id = UINT32_MAX,
                        .global = false,
                        .is_capture = true,
                    };
                    if (!array_push(r->arena, &r->out->symbols, cap_sym)) {
                        sc_set_oom(r);
                        return;
                    }
                    fn_capture_t cap_entry = {
                        .outer_sym = cur_sym,
                        .local_sym = new_sym,
                        .root_sym = root_sym,
                        .slot_index = slot_idx,
                    };
                    if (!array_push(r->arena, &frame->captures, cap_entry)) {
                        sc_set_oom(r);
                        return;
                    }
                    cur_sym = new_sym;
                    changed = true;
                }
            }
        }
    }
}

resolve_t resolve_modules(arena_t *arena, const struct module_graph_t *mods,
                          diag_array_t *diags) {
    if (mods == nullptr) {
        resolve_t empty = {.oom = true};
        return empty;
    }
    const ast_t *ast = &mods->ast;
    resolve_t out = {.ast = ast, .mods = mods};
    if (arena == nullptr || ast == nullptr || ast->oom || ast->nodes.len == 0 ||
        ast->nodes.len >= (size_t)NODE_NONE) {
        out.oom = true;
        return out;
    }
    size_t n = ast->nodes.len;
    out.symbol_of = sc_alloc_filled(arena, n, sizeof *out.symbol_of, 0xFF);
    out.fn_index = sc_alloc_filled(arena, n, sizeof *out.fn_index, 0xFF);
    out.shape_of = sc_alloc_filled(arena, n, sizeof *out.shape_of, 0xFF);
    out.member_of = sc_alloc_filled(arena, n, sizeof *out.member_of, 0xFF);
    out.scope_of = sc_alloc_filled(arena, n, sizeof *out.scope_of, 0xFF);
    out.interp_of = arena_alloc_zeroed(arena, n * sizeof *out.interp_of);
    out.flags = sc_alloc_filled(arena, n, sizeof *out.flags, 0);
    uint8_t *predeclared = sc_alloc_filled(arena, n, 1, 0);
    uint8_t *reach = sc_alloc_filled(arena, n, 1, 0);
    size_t nmods = mods->modules.len;
    map_t *mod_shape_maps = arena_alloc_zeroed(arena, nmods * sizeof *mod_shape_maps);
    map_t *mod_exports = arena_alloc_zeroed(arena, nmods * sizeof *mod_exports);
    if (out.symbol_of == nullptr || out.fn_index == nullptr || out.shape_of == nullptr ||
        out.member_of == nullptr || out.scope_of == nullptr || out.interp_of == nullptr ||
        out.flags == nullptr || predeclared == nullptr || reach == nullptr ||
        mod_shape_maps == nullptr || mod_exports == nullptr) {
        out.oom = true;
        return out;
    }
    map_init(&out.shape_map, arena);
    for (size_t i = 0; i < nmods; i++) {
        map_init(&mod_shape_maps[i], arena);
        map_init(&mod_exports[i], arena);
    }

    fn_info_t main_info = {
        .node = 0,
        .body = 0,
        .lo = 0,
        .hi = (node_id_t)(n - 1),
        .parent_fn = NODE_NONE,
        .shape = SHAPE_NONE,
        .recv_sym = SYMBOL_NONE,
    };
    if (!array_push(arena, &out.fns, main_info)) {
        out.oom = true;
        return out;
    }
    out.fn_index[0] = 0;

    fn_ctx_t main_fn = {.fn = 0, .loop = NODE_NONE, .bare_return = NODE_NONE, .shape = SHAPE_NONE};
    resolver_t r = {
        .arena = arena,
        .ast = ast,
        .mods = mods,
        .mod_shape_maps = mod_shape_maps,
        .mod_exports = mod_exports,
        .diags = diags,
        .out = &out,
        .fn = &main_fn,
        .predeclared = predeclared,
        .reach = reach,
    };

    for (uint32_t ti = 0; ti < mods->ntopo && !out.oom; ti++) {
        module_id_t mi = mods->topo_order[ti];
        const xo_module_t *mod = &mods->modules.items[mi];
        if (mod->is_virtual_runtime) {
            continue;
        }
        r.cur_mod = mi;
        scope_t *file = sc_push_scope(&r, mod->file_node, true);
        if (file == nullptr) {
            break;
        }
        declare_module_imports(&r, mod);
        sc_collect_shapes(&r, mod->file_node);
        sc_resolve_stmts(&r, mod->file_node);
        collect_module_exports(&r, mod);
        sc_pop_scope(&r, file);
    }

    sc_propagate_fn_captures(&r);
    out.fns.items[0].nslots = main_fn.nslots;
    out.fns.items[0].falls_off = sc_walked_completes(&r, 0);
    bool main_opt = sc_report_script_option_shape(&r, &main_fn, out.fns.items[0].falls_off);
    out.fns.items[0].is_option = false;
    out.fns.items[0].return_unsupported =
        main_opt || sc_fn_return_unsupported(&main_fn, out.fns.items[0].falls_off);
    return out;
}

resolve_t resolve_file(arena_t *arena, const ast_t *ast, diag_array_t *diags) {
    resolve_t out = {.ast = ast};
    if (arena == nullptr || ast == nullptr || ast->oom || ast->nodes.len == 0 ||
        ast->nodes.len >= (size_t)NODE_NONE) {
        out.oom = true;
        return out;
    }
    size_t n = ast->nodes.len;
    /* 0xFF bytes make every entry SYMBOL_NONE / SHAPE_NONE / UINT32_MAX. */
    out.symbol_of = sc_alloc_filled(arena, n, sizeof *out.symbol_of, 0xFF);
    out.fn_index = sc_alloc_filled(arena, n, sizeof *out.fn_index, 0xFF);
    out.shape_of = sc_alloc_filled(arena, n, sizeof *out.shape_of, 0xFF);
    out.member_of = sc_alloc_filled(arena, n, sizeof *out.member_of, 0xFF);
    out.scope_of = sc_alloc_filled(arena, n, sizeof *out.scope_of, 0xFF);
    out.interp_of = arena_alloc_zeroed(arena, n * sizeof *out.interp_of);
    out.flags = sc_alloc_filled(arena, n, sizeof *out.flags, 0);
    uint8_t *predeclared = sc_alloc_filled(arena, n, 1, 0);
    uint8_t *reach = sc_alloc_filled(arena, n, 1, 0);
    if (out.symbol_of == nullptr || out.fn_index == nullptr || out.shape_of == nullptr ||
        out.member_of == nullptr || out.scope_of == nullptr || out.interp_of == nullptr ||
        out.flags == nullptr || predeclared == nullptr || reach == nullptr) {
        out.oom = true;
        return out;
    }
    map_init(&out.shape_map, arena);

    fn_info_t main_info = {.node = 0, .body = 0, .lo = 0, .hi = (node_id_t)(n - 1), .parent_fn = NODE_NONE, .shape = SHAPE_NONE, .recv_sym = SYMBOL_NONE};
    if (!array_push(arena, &out.fns, main_info)) {
        out.oom = true;
        return out;
    }
    out.fn_index[0] = 0;

    fn_ctx_t main_fn = {.fn = 0, .loop = NODE_NONE, .bare_return = NODE_NONE, .shape = SHAPE_NONE};
    resolver_t r = {
        .arena = arena,
        .ast = ast,
        .diags = diags,
        .out = &out,
        .fn = &main_fn,
        .predeclared = predeclared,
        .reach = reach,
    };
    scope_t *file = sc_push_scope(&r, 0, true);
    if (file != nullptr) {
        sc_collect_shapes(&r, 0);
        sc_resolve_stmts(&r, 0);
        sc_pop_scope(&r, file);
    }
    sc_propagate_fn_captures(&r);
    out.fns.items[0].nslots = main_fn.nslots;
    out.fns.items[0].falls_off = sc_walked_completes(&r, 0);
    bool main_opt = sc_report_script_option_shape(&r, &main_fn, out.fns.items[0].falls_off);
    out.fns.items[0].is_option = false;
    out.fns.items[0].return_unsupported =
        main_opt || sc_fn_return_unsupported(&main_fn, out.fns.items[0].falls_off);
    return out;
}
