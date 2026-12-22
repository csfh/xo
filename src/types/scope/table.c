/*
 * types/scope/table.c - Lexical scopes, symbol declaration/lookup, and
 * name-resolution diagnostics.
 */

#include "types/scope/internal.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "base/map.h"
#include "modules/loader.h"
#include "syntax/parser.h"
#include "types/types.h"

const char *bind_kind_name(bind_kind_t kind) {
    switch (kind) {
    case BIND_DOLLAR:
        return "$";
    case BIND_TILDE:
        return "~";
    case BIND_HASH:
        return "#";
    case BIND_PARAM:
        return "param";
    case BIND_MODULE:
        return "module";
    }
    return "?";
}

shape_id_t resolve_find_shape(const resolve_t *names, str_t name) {
    if (names == nullptr || name.ptr == nullptr) {
        return SHAPE_NONE;
    }
    void *found = nullptr;
    if (map_lookup(&names->shape_map, name, &found)) {
        return (shape_id_t)(uintptr_t)found;
    }
    return SHAPE_NONE;
}

const shape_member_t *resolve_find_member(const resolve_t *names, shape_id_t sid, str_t name) {
    if (names == nullptr || sid == SHAPE_NONE || (size_t)sid >= names->shapes.len ||
        name.ptr == nullptr) {
        return nullptr;
    }
    const shape_info_t *shape = &names->shapes.items[sid];
    void *found = nullptr;
    if (map_lookup(&shape->member_map, name, &found)) {
        size_t idx = (size_t)(uintptr_t)found;
        if (idx < shape->members.len) {
            return &shape->members.items[idx];
        }
    }
    return nullptr;
}

/* Message for an unsupported target of a call or assignment, or NULL. */
const char *sc_unsupported_target(const ast_t *ast, node_id_t id) {
    const ast_node_t *node = ast_get(ast, id);
    if (node == nullptr) {
        return nullptr;
    }
    switch (node->kind) {
    case AST_PATH:
        return "multi-segment paths are not supported yet in check v0";
    default:
        return nullptr;
    }
}

const char *resolve_unsupported(const ast_t *ast, node_id_t id) {
    const ast_node_t *node = ast_get(ast, id);
    if (node == nullptr) {
        return nullptr;
    }
    switch (node->kind) {
    case AST_BYTES:
        return "byte strings are not supported yet in check v0";
    case AST_LOCATOR:
        return "locators are not supported yet in check v0";
    case AST_DURATION:
        return "durations are not supported yet in check v0";
    case AST_OBJECT:
    case AST_OBJ_FIELD:
        return "objects are not supported yet in check v0";
    case AST_PATH:
        return sc_unsupported_target(ast, id);
    case AST_DOT:
    case AST_DOT_DOT:
        return "import paths are not supported yet in check v0";
    case AST_SPAWN:
        return "spawn is not supported yet in check v0";
    case AST_JOIN:
        return "join is not supported yet in check v0";
    case AST_CLOSURE:
        return "closures are not supported yet in check v0";
    case AST_BINARY:
        return node->op == TOK_DOT_DOT ? "'..' ranges are only supported as a for-in iterable"
                                       : nullptr;
    case AST_CALL: {
        const ast_node_t *callee = ast_get(ast, node->a);
        if (callee == nullptr || callee->kind == AST_IDENT || callee->kind == AST_ERROR ||
            callee->kind == AST_FIELD || callee->kind == AST_CALL ||
            callee->kind == AST_INDEX || callee->kind == AST_GROUP ||
            callee->kind == AST_FUNCTION) {
            return nullptr;
        }
        if (callee->kind == AST_RECEIVER && callee->a != NODE_NONE) {
            return nullptr;
        }
        const char *target = sc_unsupported_target(ast, node->a);
        return target != nullptr
                   ? target
                   : "calls through an expression are not supported yet in check v0 "
                     "(only direct calls to a named function)";
    }
    case AST_ASSIGN: {
        const ast_node_t *target = ast_get(ast, node->a);
        if (target == nullptr || target->kind == AST_IDENT || target->kind == AST_ERROR ||
            target->kind == AST_FIELD || target->kind == AST_RECEIVER ||
            target->kind == AST_INDEX) {
            return nullptr;
        }
        const char *message = sc_unsupported_target(ast, node->a);
        return message != nullptr ? message
                                  : "assignment to this target is not supported yet in check v0";
    }
    default:
        return nullptr;
    }
}


/* Marks the result unusable after an allocation failure. */
void sc_set_oom(resolver_t *r) {
    r->out->oom = true;
}

/*
 * Enters one level of recursion at node `id`. Returns false, reporting the
 * first time, when RESOLVE_MAX_DEPTH is reached; the node is then flagged
 * RESOLVE_F_TOO_DEEP for the checker and must not be entered. Pair a true
 * return with sc_leave().
 */
bool sc_enter(resolver_t *r, node_id_t id) {
    if (r->depth >= RESOLVE_MAX_DEPTH) {
        /* In unreachable code the report is silent, so it waits for live code. */
        if (!r->depth_reported && r->dead == 0) {
            REPORT(r, id, "nesting too deep to check");
            r->depth_reported = true;
        }
        r->out->flags[id] |= RESOLVE_F_TOO_DEEP;
        if (r->fn != nullptr && r->dead == 0) {
            r->fn->cut = true;
        }
        return false;
    }
    r->depth++;
    return true;
}

void sc_leave(resolver_t *r) {
    r->depth--;
}

/* Pushes a scope over `block` in the current function. NULL on OOM. */
scope_t *sc_push_scope(resolver_t *r, node_id_t block, bool file) {
    scope_t *scope = arena_new(r->arena, scope_t);
    if (scope == nullptr) {
        sc_set_oom(r);
        return nullptr;
    }
    map_init(&scope->names, r->arena);
    scope->parent = r->scope;
    scope->fn = r->fn->fn;
    scope->block = block;
    scope->id = r->out->nscopes++;
    scope->file = file;
    if (block != NODE_NONE && block < r->ast->nodes.len) {
        r->out->scope_of[block] = scope->id;
    }
    r->scope = scope;
    return scope;
}

void sc_pop_scope(resolver_t *r, scope_t *scope) {
    r->scope = scope->parent;
}

/* The name of identifier node `id`, or an empty slice for any other node. */
str_t sc_ident_name(const ast_t *ast, node_id_t id) {
    const ast_node_t *node = ast_get(ast, id);
    if (node == nullptr || node->kind != AST_IDENT) {
        return (str_t){0};
    }
    return ast_node_text(ast, id);
}

/*
 * True when `value`, a symbol id from a scope's `names`, is a function
 * pre-declared in the current namespace whose binding statement the walk
 * has not reached: code of that namespace does not see it yet. See
 * "Functions before their binding".
 */
static bool not_bound_yet(const resolver_t *r, const void *value) {
    symbol_id_t symbol = (symbol_id_t)(uintptr_t)value;
    return (r->predeclared[r->out->symbols.items[symbol].decl] & ~PREDECLARED_SHADOW) ==
           PREDECLARED;
}

/*
 * True when the current function's namespace (see "Namespaces") binds
 * `name`; stores the symbol in `*out` (when not NULL).
 */
bool sc_in_namespace(const resolver_t *r, str_t name, symbol_id_t *out) {
    for (const scope_t *scope = r->scope; scope != nullptr && scope->fn == r->fn->fn;
         scope = scope->parent) {
        void *value = nullptr;
        if (map_lookup(&scope->names, name, &value) && !not_bound_yet(r, value)) {
            if (out != nullptr) {
                *out = (symbol_id_t)(uintptr_t)value;
            }
            return true;
        }
    }
    return false;
}

/*
 * Finds `name` in the scope chain; stores the symbol in `*out` unless
 * missing. Of the names bound outside the current function, a pre-declared
 * function (`$ g = (...) { ... }`) and a `#` constant are usable: their
 * values are known statically, so nothing has to be carried into the inner
 * function. Every other outer name is a capture; see "Walk".
 */
lookup_t sc_lookup(const resolver_t *r, str_t name, symbol_id_t *out) {
    for (const scope_t *scope = r->scope; scope != nullptr; scope = scope->parent) {
        void *value = nullptr;
        if (map_lookup(&scope->names, name, &value)) {
            if (scope->fn == r->fn->fn && not_bound_yet(r, value)) {
                continue;
            }
            *out = (symbol_id_t)(uintptr_t)value;
            const symbol_t *sym = &r->out->symbols.items[*out];
            if (scope->fn == r->fn->fn) {
                return LOOKUP_FOUND;
            }
            if (sym->kind == BIND_HASH || sym->kind == BIND_MODULE) {
                return LOOKUP_OUTER;
            }
            /*
             * Top-level global functions and self-recursion stay direct
             * (non-captured). Non-global nested functions also stay LOOKUP_OUTER
             * for direct calls; any local value binding (`$`, `~`, param) from
             * an enclosing function is captured by value.
             */
            if (sym->fn_value != NODE_NONE) {
                return LOOKUP_OUTER;
            }
            return LOOKUP_CAPTURE;
        }
    }
    return LOOKUP_MISSING;
}

/*
 * Declares `name` in the current scope for declaration `decl` and returns
 * its symbol, or SYMBOL_NONE on OOM. When the name would shadow a binding
 * (one of the current namespace, or for anything but a parameter, an outer
 * function or constant the body could use; see "Namespaces"), that is
 * reported at `name_node`, and the new binding is still made (hiding the
 * old one in this scope) so its uses check against what was written there
 * instead of cascading from the old binding's type.
 */
symbol_id_t sc_declare_sym(resolver_t *r, node_id_t name_node, node_id_t decl,
                               bind_kind_t kind, node_id_t fn_value, bool *outer_shadow) {
    str_t name = sc_ident_name(r->ast, name_node);
    symbol_id_t old = SYMBOL_NONE;
    lookup_t found = sc_lookup(r, name, &old);
    if (r->scope->file && sc_find_shape_in_mod(r, name) != SHAPE_NONE) {
        REPORT(r, name_node, "'%.*s' is already declared as a shape", STR_ARG(name));
    } else if (found == LOOKUP_FOUND) {
        REPORT(r, name_node, "'%.*s' is already declared (names cannot be shadowed)",
               STR_ARG(name));
    } else if (found == LOOKUP_OUTER && kind != BIND_PARAM) {
        if (outer_shadow != nullptr) {
            *outer_shadow = true;
        } else {
            REPORT(r, name_node,
                   "'%.*s' is already declared outside this function (names cannot be shadowed)",
                   STR_ARG(name));
        }
    }
    if (r->out->symbols.len >= (size_t)SYMBOL_NONE) {
        sc_set_oom(r);
        return SYMBOL_NONE;
    }
    symbol_id_t id = (symbol_id_t)r->out->symbols.len;
    symbol_t symbol = {
        .name = name,
        .decl = decl,
        .fn = r->fn->fn,
        .fn_value = fn_value,
        .slot = {.scope = r->scope->id, .index = r->fn->nslots++},
        .kind = kind,
        .mod_id = UINT32_MAX,
        .global = r->scope->file,
    };
    if (!array_push(r->arena, &r->out->symbols, symbol) ||
        !map_put(&r->scope->names, name, (void *)(uintptr_t)id)) {
        sc_set_oom(r);
        return SYMBOL_NONE;
    }
    r->out->symbol_of[decl] = id;
    return id;
}

symbol_id_t sc_declare(resolver_t *r, node_id_t name_node, node_id_t decl, bind_kind_t kind,
                           node_id_t fn_value) {
    return sc_declare_sym(r, name_node, decl, kind, fn_value, nullptr);
}

/* Outcome of declared_later(). */
typedef enum : uint8_t {
    LATER_NONE,    /* no later binding */
    LATER_USABLE,  /* bound later, and usable here once bound */
    LATER_CAPTURE, /* bound later outside this function, as a value: a capture */
} later_t;

/*
 * Builds `scope->later`: every binding item of the block's statements, by
 * name, in statement order. Returns false on OOM.
 */
static bool index_later(resolver_t *r, scope_t *scope) {
    map_init(&scope->later, r->arena);
    scope->indexed = true;
    node_list_t stmts = ast_kids(r->ast, scope->block);
    /* Backwards, so each binding is put in front of the later ones. */
    for (uint32_t i = stmts.len; i-- > 0;) {
        const ast_node_t *stmt = ast_get(r->ast, stmts.items[i]);
        if (stmt == nullptr) {
            continue;
        }
        if (stmt->kind == AST_EFFECT) {
            str_t name = stmt->a != NODE_NONE ? sc_ident_name(r->ast, stmt->a) : (str_t){0};
            if (name.ptr == nullptr) {
                continue;
            }
            later_name_t *entry = map_get(&scope->later, name);
            if (entry == nullptr) {
                entry = arena_new(r->arena, later_name_t);
                if (entry == nullptr || !map_put(&scope->later, name, entry)) {
                    return false;
                }
            }
            later_bind_t *bind = arena_new(r->arena, later_bind_t);
            if (bind == nullptr) {
                return false;
            }
            *bind = (later_bind_t){
                .next = entry->first, .item = stmt->a, .stmt = stmts.items[i], .index = i};
            entry->first = entry->at = bind;
            continue;
        }
        if (stmt->kind != AST_DOLLAR_BIND && stmt->kind != AST_TILDE_BIND &&
            stmt->kind != AST_HASH_BIND) {
            continue;
        }
        node_list_t items = ast_kids(r->ast, stmts.items[i]);
        for (uint32_t j = items.len; j-- > 0;) {
            const ast_node_t *item = ast_get(r->ast, items.items[j]);
            str_t name = item != nullptr && item->kind == AST_BIND_ITEM
                             ? sc_ident_name(r->ast, item->a)
                             : (str_t){0};
            if (name.ptr == nullptr) {
                continue;
            }
            later_name_t *entry = map_get(&scope->later, name);
            if (entry == nullptr) {
                entry = arena_new(r->arena, later_name_t);
                if (entry == nullptr || !map_put(&scope->later, name, entry)) {
                    return false;
                }
            }
            later_bind_t *bind = arena_new(r->arena, later_bind_t);
            if (bind == nullptr) {
                return false;
            }
            *bind = (later_bind_t){
                .next = entry->first, .item = items.items[j], .stmt = stmts.items[i], .index = i};
            entry->first = entry->at = bind;
        }
    }
    return true;
}

/*
 * Whether a statement at or after the current one, in any enclosing
 * block, binds `name`. See "Use before definition" in the file comment.
 */
static later_t declared_later(resolver_t *r, str_t name) {
    for (scope_t *scope = r->scope; scope != nullptr; scope = scope->parent) {
        if (!scope->indexed && !index_later(r, scope)) {
            sc_set_oom(r);
            return LATER_NONE;
        }
        later_name_t *entry = map_get(&scope->later, name);
        if (entry == nullptr) {
            continue;
        }
        /* `cur` only grows while a block is walked, save one reset after pre-declaring. */
        if (scope->cur < entry->from) {
            entry->at = entry->first;
        }
        entry->from = scope->cur;
        while (entry->at != nullptr && entry->at->index < scope->cur) {
            entry->at = entry->at->next;
        }
        if (entry->at == nullptr) {
            continue;
        }
        /* The rules of sc_lookup(), for a binding not declared yet. */
        const ast_node_t *stmt = ast_get(r->ast, entry->at->stmt);
        const ast_node_t *init = stmt->kind == AST_EFFECT
                                     ? nullptr
                                     : ast_get(r->ast, ast_get(r->ast, entry->at->item)->b);
        bool function = stmt->kind != AST_TILDE_BIND && stmt->kind != AST_EFFECT &&
                        init != nullptr && init->kind == AST_FUNCTION;
        bool usable = scope->fn == r->fn->fn || stmt->kind == AST_HASH_BIND || function;
        return usable ? LATER_USABLE : LATER_CAPTURE;
    }
    return LATER_NONE;
}

/*
 * Ensures `target_sym` (owned by an enclosing function frame) is captured by
 * value along the active `fn_ctx_t` chain down to `r->fn`, creating synthetic
 * immutable capture symbols in any intermediate frames (flat captures).
 * Returns the local capture symbol id inside `r->fn`, or SYMBOL_NONE on OOM.
 */
symbol_id_t sc_capture_symbol(resolver_t *r, symbol_id_t target_sym) {
    if (target_sym == SYMBOL_NONE || (size_t)target_sym >= r->out->symbols.len) {
        return SYMBOL_NONE;
    }
    const symbol_t *orig = &r->out->symbols.items[target_sym];
    if (orig->fn == r->fn->fn) {
        return target_sym;
    }
    /* Collect frames from `r->fn` up to (but excluding) the owner frame. */
    fn_ctx_t *chain_buf[64];
    fn_ctx_t **chain = chain_buf;
    size_t depth = 0;
    size_t cap = 64;
    for (fn_ctx_t *cur = r->fn; cur != nullptr && cur->fn != orig->fn; cur = cur->parent) {
        if (depth == cap) {
            size_t next = cap * 2;
            fn_ctx_t **grown = arena_alloc(r->arena, next * sizeof *grown);
            if (grown == nullptr) {
                sc_set_oom(r);
                return SYMBOL_NONE;
            }
            memcpy(grown, chain, depth * sizeof *grown);
            chain = grown;
            cap = next;
        }
        chain[depth++] = cur;
    }
    if (depth == 0) {
        return target_sym;
    }

    symbol_id_t cur_sym = target_sym;
    for (size_t i = depth; i-- > 0;) {
        fn_ctx_t *frame = chain[i];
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
            return SYMBOL_NONE;
        }
        symbol_id_t new_sym = (symbol_id_t)r->out->symbols.len;
        uint32_t slot_idx = frame->nslots++;
        /* Copy name/decl from orig before array_push reallocates symbols. */
        str_t cname = r->out->symbols.items[target_sym].name;
        node_id_t cdecl = r->out->symbols.items[target_sym].decl;
        node_id_t cfnval = r->out->symbols.items[target_sym].fn_value;
        symbol_t cap_sym = {
            .name = cname,
            .decl = cdecl,
            .fn = frame->fn,
            .fn_value = cfnval,
            .slot = {.scope = frame->body_scope, .index = slot_idx},
            .kind = BIND_DOLLAR,
            .mod_id = UINT32_MAX,
            .global = false,
            .is_capture = true,
        };
        if (!array_push(r->arena, &r->out->symbols, cap_sym)) {
            sc_set_oom(r);
            return SYMBOL_NONE;
        }
        fn_capture_t cap_entry = {
            .outer_sym = cur_sym,
            .local_sym = new_sym,
            .root_sym = target_sym,
            .slot_index = slot_idx,
        };
        if (!array_push(r->arena, &frame->captures, cap_entry)) {
            sc_set_oom(r);
            return SYMBOL_NONE;
        }
        cur_sym = new_sym;
    }
    return cur_sym;
}

/* Reports the capture-assignment or later-capture error of `name` at `at`. */
void sc_report_capture(resolver_t *r, node_id_t at, str_t name, bool assign) {
    if (assign) {
        REPORT(r, at,
               "cannot assign to '%.*s' here: it is captured by value from an enclosing function",
               STR_ARG(name));
    } else {
        REPORT(r, at, "'%.*s' is used before its definition", STR_ARG(name));
    }
}

/* Reports a name that sc_lookup() did not find, at `at`: a read, or a write when `assign`. */
void sc_report_missing(resolver_t *r, node_id_t at, str_t name, bool assign) {
    switch (declared_later(r, name)) {
    case LATER_USABLE:
        REPORT(r, at, "'%.*s' is used before its definition", STR_ARG(name));
        break;
    case LATER_CAPTURE:
        sc_report_capture(r, at, name, assign);
        break;
    case LATER_NONE:
        REPORT(r, at, "undefined name '%.*s'", STR_ARG(name));
        break;
    }
}

/* Resolves the identifier use `id`. */
void sc_resolve_use(resolver_t *r, node_id_t id) {
    str_t name = sc_ident_name(r->ast, id);
    symbol_id_t symbol = SYMBOL_NONE;
    switch (sc_lookup(r, name, &symbol)) {
    case LOOKUP_FOUND:
    case LOOKUP_OUTER: {
        const symbol_t *sym = &r->out->symbols.items[symbol];
        if (sym->kind == BIND_MODULE) {
            REPORT(r, id, "'%.*s' is a module; use '%.*s.<name>'",
                   STR_ARG(name), STR_ARG(name));
        } else {
            r->out->symbol_of[id] = symbol;
            if (sym->fn_value != NODE_NONE && sym->fn_value != r->fn->fn && r->fn->fn != 0) {
                fn_ref_t ref = {.caller_fn = r->fn->fn, .callee_fn = sym->fn_value};
                if (!array_push(r->arena, &r->fn_refs, ref)) {
                    sc_set_oom(r);
                }
            }
        }
        break;
    }
    case LOOKUP_CAPTURE: {
        /* A loop invariant is part of the body; the other clauses are its interface. */
        if (r->contract == CONTRACT_FUNCTION || r->contract == CONTRACT_SHAPE) {
            REPORT(r, id,
                   "a contract cannot use '%.*s', which is bound outside the %s (only parameters, "
                   "functions and '#' constants)",
                   STR_ARG(name), r->contract == CONTRACT_SHAPE ? "shape" : "function");
            break;
        }
        symbol_id_t local_sym = sc_capture_symbol(r, symbol);
        if (local_sym != SYMBOL_NONE) {
            r->out->symbol_of[id] = local_sym;
        }
        break;
    }
    case LOOKUP_MISSING:
        if (r->contract == CONTRACT_LOOP && r->loop_var.len > 0 && str_eq(name, r->loop_var)) {
            REPORT(r, id,
                   "a loop invariant cannot use the loop variable '%.*s' (it is checked "
                   "between iterations)",
                   STR_ARG(name));
            break;
        }
        sc_report_missing(r, id, name, false);
        break;
    }
}

/*
 * Records that `record` (a `~` bind item or an AST_ASSIGN target ident)
 * assigns `symbol`, or reports at `at` that the symbol cannot be assigned.
 */
void sc_resolve_assign_to(resolver_t *r, node_id_t at, node_id_t record, symbol_id_t symbol) {
    const symbol_t *sym = &r->out->symbols.items[symbol];
    /* Parameters are mutable, like `~` bindings. */
    if (sym->kind != BIND_TILDE && sym->kind != BIND_PARAM) {
        const char *why = sym->kind == BIND_HASH ? "it is a constant bound with '#'"
                                                 : "it is immutable, bound with '$'";
        REPORT(r, at, "cannot assign to '%.*s': %s", STR_ARG(sym->name), why);
        return;
    }
    r->out->symbol_of[record] = symbol;
    r->out->flags[record] |= RESOLVE_F_ASSIGN;
}

