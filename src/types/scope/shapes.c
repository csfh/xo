/*
 * types/scope/shapes.c - Shape declarations, @ blocks, literals, and field/index writes.
 */

#include "modules/loader.h"
#include "types/scope/internal.h"

shape_id_t sc_find_shape_in_mod(const resolver_t *r, str_t name) {
    if (r->mod_shape_maps != nullptr) {
        void *val = nullptr;
        if (map_lookup(&r->mod_shape_maps[r->cur_mod], name, &val)) {
            return (shape_id_t)(uintptr_t)val;
        }
        return SHAPE_NONE;
    }
    return resolve_find_shape(r->out, name);
}

void sc_resolve_named_struct(resolver_t *r, node_id_t id, const ast_node_t *node) {
    node_list_t segments = ast_kids(r->ast, node->a);
    shape_id_t sid = SHAPE_NONE;
    str_t sname = {0};
    node_id_t err_node = segments.len > 0 ? segments.items[0] : node->a;
    if (segments.len == 2 && r->mods != nullptr && r->mod_exports != nullptr) {
        str_t mname = sc_ident_name(r->ast, segments.items[0]);
        sname = sc_ident_name(r->ast, segments.items[1]);
        err_node = segments.items[1];
        symbol_id_t msym = SYMBOL_NONE;
        if (sc_lookup(r, mname, &msym) != LOOKUP_MISSING &&
            r->out->symbols.items[msym].kind == BIND_MODULE) {
            uint32_t tmod = r->out->symbols.items[msym].mod_id;
            void *raw = nullptr;
            if (tmod < r->mods->modules.len &&
                map_lookup(&r->mod_exports[tmod], sname, &raw) && raw != nullptr) {
                const mod_export_t *exp = raw;
                if (exp->is_shape) {
                    sid = exp->shape;
                } else {
                    REPORT(r, err_node, "'%.*s.%.*s' is not a shape",
                           STR_ARG(mname), STR_ARG(sname));
                    return;
                }
            } else {
                REPORT(r, err_node, "module '%.*s' does not export shape '%.*s'",
                       STR_ARG(mname), STR_ARG(sname));
                return;
            }
        } else {
            REPORT(r, node->a, "multi-segment paths are not supported yet in check v0");
            return;
        }
    } else if (segments.len != 1) {
        REPORT(r, node->a, "multi-segment paths are not supported yet in check v0");
        return;
    } else {
        sname = sc_ident_name(r->ast, segments.items[0]);
        sid = sc_find_shape_in_mod(r, sname);
    }
    if (sid == SHAPE_NONE) {
        REPORT(r, err_node, "unknown shape '%.*s'", STR_ARG(sname));
        const ast_node_t *obj = ast_get(r->ast, node->b);
        if (obj != nullptr && obj->kind == AST_OBJECT) {
            node_list_t fields = ast_kids(r->ast, node->b);
            for (uint32_t i = 0; i < fields.len; i++) {
                const ast_node_t *f = ast_get(r->ast, fields.items[i]);
                if (f != nullptr && f->kind == AST_OBJ_FIELD) {
                    sc_resolve_expr(r, f->b);
                }
            }
        }
        return;
    }
    r->out->shape_of[id] = sid;
    const shape_info_t *shape = &r->out->shapes.items[sid];
    bool *seen = shape->nfields > 0 ? sc_alloc_filled(r->arena, shape->nfields, 1, 0) : nullptr;
    if (shape->nfields > 0 && seen == nullptr) {
        sc_set_oom(r);
        return;
    }
    const ast_node_t *obj = ast_get(r->ast, node->b);
    if (obj != nullptr && obj->kind == AST_OBJECT) {
        node_list_t fields = ast_kids(r->ast, node->b);
        for (uint32_t i = 0; i < fields.len; i++) {
            const ast_node_t *f = ast_get(r->ast, fields.items[i]);
            if (f == nullptr || f->kind != AST_OBJ_FIELD) {
                continue;
            }
            sc_resolve_expr(r, f->b);
            str_t key = sc_ident_name(r->ast, f->a);
            if (key.ptr == nullptr) {
                continue;
            }
            const shape_member_t *mem = resolve_find_member(r->out, sid, key);
            if (mem == nullptr) {
                REPORT(r, f->a, "shape '%.*s' has no field '%.*s'", STR_ARG(shape->name),
                       STR_ARG(key));
            } else if (mem->kind == MEMBER_METHOD) {
                REPORT(r, f->a, "'%.*s' of shape '%.*s' is a method, not a field",
                       STR_ARG(key), STR_ARG(shape->name));
            } else if (seen[mem->field_index]) {
                REPORT(r, f->a, "duplicate field '%.*s' in '%.*s' literal",
                       STR_ARG(key), STR_ARG(shape->name));
            } else {
                seen[mem->field_index] = true;
            }
        }
    }
    for (size_t i = 0; i < shape->members.len; i++) {
        const shape_member_t *mem = &shape->members.items[i];
        if (mem->kind == MEMBER_FIELD && mem->default_expr == NODE_NONE &&
            !seen[mem->field_index]) {
            REPORT(r, id, "missing required field '%.*s' in '%.*s' literal",
                   STR_ARG(mem->name), STR_ARG(shape->name));
        }
    }
}


/*
 * Collects all top-level `%` shape declarations and `@` extension blocks
 * before file-scope statements are walked, so shapes and their members are
 * visible in any order.
 */
void sc_collect_shapes(resolver_t *r, node_id_t file_block) {
    node_list_t stmts = ast_kids(r->ast, file_block);

    /* Pass 1: primary `% name { ... }` declarations. */
    for (uint32_t i = 0; i < stmts.len && !r->out->oom; i++) {
        node_id_t sid_node = stmts.items[i];
        const ast_node_t *stmt = ast_get(r->ast, sid_node);
        if (stmt == nullptr || stmt->kind != AST_PERCENT_SHAPE) {
            continue;
        }
        str_t name = sc_ident_name(r->ast, stmt->a);
        if (name.ptr == nullptr) {
            continue;
        }
        map_t *smap = r->mod_shape_maps != nullptr ? &r->mod_shape_maps[r->cur_mod]
                                                     : &r->out->shape_map;
        if (map_has(smap, name)) {
            REPORT(r, stmt->a, "shape '%.*s' is already declared", STR_ARG(name));
            continue;
        }
        if (r->out->shapes.len >= (size_t)SHAPE_NONE) {
            sc_set_oom(r);
            return;
        }
        shape_id_t sid = (shape_id_t)r->out->shapes.len;
        shape_info_t info = {.name = name, .decl = sid_node};
        map_init(&info.member_map, r->arena);
        if (!array_push(r->arena, &r->out->shapes, info) ||
            !map_put(smap, name, (void *)(uintptr_t)sid)) {
            sc_set_oom(r);
            return;
        }
        r->out->shape_of[sid_node] = sid;
    }

    /* Pass 2: match `@ name { ... }` blocks to their `%` declaration. */
    for (uint32_t i = 0; i < stmts.len && !r->out->oom; i++) {
        node_id_t aid_node = stmts.items[i];
        const ast_node_t *stmt = ast_get(r->ast, aid_node);
        if (stmt == nullptr || stmt->kind != AST_AT_SHAPE) {
            continue;
        }
        str_t name = sc_ident_name(r->ast, stmt->a);
        if (name.ptr == nullptr) {
            continue;
        }
        shape_id_t sid = sc_find_shape_in_mod(r, name);
        if (sid == SHAPE_NONE) {
            REPORT(r, stmt->a, "shape '%.*s' is not declared (missing '%% %.*s')",
                   STR_ARG(name), STR_ARG(name));
            continue;
        }
        r->out->shape_of[aid_node] = sid;
    }

    /* Pass 3: collect members from `%` blocks first, then `@` blocks. */
    for (int pass = 0; pass < 2 && !r->out->oom; pass++) {
        ast_kind_t want = pass == 0 ? AST_PERCENT_SHAPE : AST_AT_SHAPE;
        for (uint32_t i = 0; i < stmts.len && !r->out->oom; i++) {
            node_id_t decl_node = stmts.items[i];
            const ast_node_t *stmt = ast_get(r->ast, decl_node);
            if (stmt == nullptr || stmt->kind != want) {
                continue;
            }
            shape_id_t sid = r->out->shape_of[decl_node];
            if (sid == SHAPE_NONE) {
                continue;
            }
            shape_info_t *shape = &r->out->shapes.items[sid];
            const ast_node_t *block = ast_get(r->ast, stmt->b);
            if (block == nullptr || block->kind != AST_BLOCK) {
                continue;
            }
            node_list_t body = ast_kids(r->ast, stmt->b);
            for (uint32_t j = 0; j < body.len && !r->out->oom; j++) {
                node_id_t mstmt_id = body.items[j];
                const ast_node_t *mstmt = ast_get(r->ast, mstmt_id);
                if (mstmt == nullptr || mstmt->kind == AST_ERROR) {
                    if (mstmt != nullptr) {
                        r->out->has_errors = true;
                    }
                    continue;
                }
                if (mstmt->kind != AST_DOLLAR_BIND && mstmt->kind != AST_TILDE_BIND &&
                    mstmt->kind != AST_HASH_BIND) {
                    REPORT(r, mstmt_id,
                           "shape body may only contain '$', '~', or '#' bindings");
                    continue;
                }
                node_list_t items = ast_kids(r->ast, mstmt_id);
                if (items.len != 1) {
                    REPORT(r, mstmt_id, "shape member binding must have a single item");
                    continue;
                }
                node_id_t item_id = items.items[0];
                const ast_node_t *item = ast_get(r->ast, item_id);
                if (item == nullptr || item->kind != AST_BIND_ITEM) {
                    continue;
                }
                str_t mname = sc_ident_name(r->ast, item->a);
                if (mname.ptr == nullptr) {
                    continue;
                }
                if (map_has(&shape->member_map, mname)) {
                    REPORT(r, item->a, "duplicate member '%.*s' in shape '%.*s'",
                           STR_ARG(mname), STR_ARG(shape->name));
                    continue;
                }
                bind_kind_t bkind = mstmt->kind == AST_TILDE_BIND ? BIND_TILDE
                                    : mstmt->kind == AST_HASH_BIND ? BIND_HASH
                                                                   : BIND_DOLLAR;
                if (bkind == BIND_HASH && !sc_screaming_snake(mname)) {
                    REPORT(r, item->a, "'#' constant name '%.*s' must be SCREAMING_SNAKE_CASE",
                           STR_ARG(mname));
                }
                const ast_node_t *init = ast_get(r->ast, item->b);
                bool is_method = init != nullptr && init->kind == AST_FUNCTION;
                shape_member_t mem = {
                    .name = mname,
                    .decl = item_id,
                    .fn_node = is_method ? item->b : NODE_NONE,
                    .default_expr = is_method ? NODE_NONE : item->b,
                    .field_index = is_method ? UINT32_MAX : shape->nfields++,
                    .kind = is_method ? MEMBER_METHOD : MEMBER_FIELD,
                    .bind_kind = bkind,
                };
                uint32_t midx = (uint32_t)shape->members.len;
                if (!array_push(r->arena, &shape->members, mem) ||
                    !map_put(&shape->member_map, mname, (void *)(uintptr_t)midx)) {
                    sc_set_oom(r);
                    return;
                }
                r->out->shape_of[item_id] = sid;
                r->out->member_of[item_id] = midx;
            }
        }
    }

    if (r->out->shapes.len > 0) {
        r->out->shape_names = arena_alloc(r->arena, r->out->shapes.len * sizeof *r->out->shape_names);
        if (r->out->shape_names == nullptr) {
            sc_set_oom(r);
            return;
        }
        for (size_t i = 0; i < r->out->shapes.len; i++) {
            r->out->shape_names[i] = r->out->shapes.items[i].name;
        }
    }
}

/* Resolves field defaults and method bodies inside a `%` or `@` shape block. */
void sc_resolve_shape_block(resolver_t *r, node_id_t stmt_id, const ast_node_t *stmt) {
    if (!r->scope->file) {
        REPORT(r, stmt_id, "shapes can only be declared at the file scope");
        return;
    }
    shape_id_t sid = r->out->shape_of[stmt_id];
    if (sid == SHAPE_NONE) {
        return;
    }
    if (stmt->kind == AST_PERCENT_SHAPE && stmt->c != NODE_NONE) {
        sc_resolve_shape_invariants(r, stmt->c, sid);
    }
    shape_info_t *shape = &r->out->shapes.items[sid];
    const ast_node_t *block = ast_get(r->ast, stmt->b);
    if (block == nullptr || block->kind != AST_BLOCK) {
        return;
    }
    node_list_t body = ast_kids(r->ast, stmt->b);
    for (uint32_t i = 0; i < body.len && !r->out->oom; i++) {
        const ast_node_t *mstmt = ast_get(r->ast, body.items[i]);
        if (mstmt == nullptr || (mstmt->kind != AST_DOLLAR_BIND && mstmt->kind != AST_TILDE_BIND &&
                                 mstmt->kind != AST_HASH_BIND)) {
            continue;
        }
        node_list_t items = ast_kids(r->ast, body.items[i]);
        if (items.len != 1) {
            continue;
        }
        node_id_t item_id = items.items[0];
        uint32_t midx = r->out->member_of[item_id];
        if (midx == UINT32_MAX || r->out->shape_of[item_id] != sid) {
            continue;
        }
        shape_member_t *mem = &shape->members.items[midx];
        if (mem->kind == MEMBER_METHOD) {
            sc_resolve_function_or_method(r, mem->fn_node, mem->name, sid);
        } else if (mem->default_expr != NODE_NONE) {
            sc_resolve_expr(r, mem->default_expr);
            node_id_t bad = sc_non_constant(r, mem->default_expr);
            if (bad != NODE_NONE) {
                if (ast_get(r->ast, bad)->kind == AST_IDENT &&
                    r->out->symbol_of[bad] != SYMBOL_NONE &&
                    r->out->symbols.items[r->out->symbol_of[bad]].kind == BIND_HASH) {
                    /* Built on a rejected `#`: already reported. */
                } else {
                    REPORT(r, bad,
                           "default value for field '%.*s' of shape '%.*s' must be known at "
                           "compile time",
                           STR_ARG(mem->name), STR_ARG(shape->name));
                }
            } else {
                r->out->flags[item_id] |= RESOLVE_F_CONSTANT;
                mem->has_default = true;
            }
        }
    }
}

/* Resolves an assignment to a field or index chain (`~ x.f = v`, `~ xs[i] = v`, `~ .f[] = v`). */
void sc_resolve_field_assign(resolver_t *r, const ast_node_t *node) {
    sc_resolve_expr(r, node->b);
    node_id_t root_id = node->a;
    const ast_node_t *root = ast_get(r->ast, root_id);
    bool saw_index = false;
    bool saw_field = false;
    while (root != nullptr && (root->kind == AST_FIELD || root->kind == AST_INDEX)) {
        if (root->kind == AST_INDEX) {
            if (saw_field) {
                REPORT(r, node->a,
                       "assigning to a field of an indexed element is not supported yet");
                return;
            }
            saw_index = true;
            if (root->b != NODE_NONE) {
                sc_resolve_expr(r, root->b);
            }
            if ((root->flags & AST_F_APPEND) != 0 && root_id != node->a) {
                REPORT(r, root_id, "append '[]' can only appear at the end of an assignment target");
            }
        } else {
            saw_field = true;
        }
        root_id = root->a;
        root = ast_get(r->ast, root_id);
    }
    if (root == nullptr || root->kind == AST_ERROR) {
        return;
    }
    if (root->kind == AST_RECEIVER) {
        if (r->fn->shape == SHAPE_NONE) {
            REPORT(r, root_id, "'.' can only be used inside a method");
        } else if (root->a == NODE_NONE) {
            REPORT(r, root_id, "cannot assign to the receiver '.'");
        } else {
            r->out->shape_of[root_id] = r->fn->shape;
        }
        return;
    }
    if (root->kind == AST_IDENT) {
        str_t name = sc_ident_name(r->ast, root_id);
        symbol_id_t symbol = SYMBOL_NONE;
        switch (sc_lookup(r, name, &symbol)) {
        case LOOKUP_FOUND: {
            const symbol_t *sym = &r->out->symbols.items[symbol];
            if (sym->kind == BIND_MODULE) {
                REPORT(r, node->a, "cannot assign to exported binding of module '%.*s'",
                       STR_ARG(sym->name));
                break;
            }
            r->out->symbol_of[root_id] = symbol;
            /*
             * Lists are primitive types: binding a list with `$` makes both the
             * binding and its elements immutable, so `~ xs[0] = v` and `~ xs[] = v`
             * require `~` (or a parameter). Maps (`std/collections/map`) are not
             * primitive; `$ m` only prevents reassigning `m` itself, so map methods
             * (`put`, `remove`, `seed`) are intentionally allowed through `$`.
             */
            if (sym->kind != BIND_TILDE && sym->kind != BIND_PARAM) {
                const char *why = sym->kind == BIND_HASH ? "it is a constant bound with '#'"
                                                         : "it is immutable, bound with '$'";
                REPORT(r, root_id, saw_index ? "cannot assign to element of '%.*s': %s"
                                             : "cannot assign to field of '%.*s': %s",
                       STR_ARG(sym->name), why);
            }
            break;
        }
        case LOOKUP_OUTER: {
            const symbol_t *sym = &r->out->symbols.items[symbol];
            const char *why = sym->kind == BIND_HASH ? "it is a constant bound with '#'"
                                                     : "it is immutable, bound with '$'";
            REPORT(r, root_id, saw_index ? "cannot assign to element of '%.*s': %s"
                                         : "cannot assign to field of '%.*s': %s",
                   STR_ARG(sym->name), why);
            break;
        }
        case LOOKUP_CAPTURE:
            sc_report_capture(r, root_id, name, true);
            break;
        case LOOKUP_MISSING:
            sc_report_missing(r, root_id, name, true);
            break;
        }
        return;
    }
    /* Temporary receiver (call result, literal, parenthesized expr, etc.). */
    sc_resolve_expr(r, root_id);
    REPORT(r, node->a, saw_index ? "cannot assign to an element of a temporary value"
                                 : "cannot assign to a field of a temporary value");
}
