/*
 * types/scope.c - The resolve pass: lexical scopes, symbols, local slots,
 * and the type-independent rules of the checker (see types/scope.h).
 *
 * Walk
 * ----
 * The pass is one recursive walk in source order. A stack of scope_t
 * records (linked through `parent`) holds the names visible at the current
 * point; entering a block pushes one and leaving it pops it. A function
 * literal is resolved where it is written, inside the scopes around it, so
 * lookups from its body see exactly what is lexically visible there.
 * Functions are closed: of the names bound outside a function, its body
 * may use only the pre-declared functions and the `#` constants. Any other
 * outer name, a top-level `$` or `~` included, is a capture, reported with
 * the hint to pass the value in as an argument.
 *
 * Namespaces
 * ----------
 * The scopes of one function (its parameter scope and every block inside
 * it) form its namespace; for <main> that is the file scope and its blocks.
 * `$` or `#` on a name the namespace already holds is an error (nothing is
 * shadowed), and `~` on such a name reassigns it. Outside the namespace,
 * the outer names a function may use cannot be bound again either: `$` or
 * `#` on one is the same shadowing error, and `~` on one is the error for
 * assigning a `$` or `#` binding. `~` on any other outer name is a capture.
 * Every other binding declares a new local; parameters may reuse any name,
 * and the parameter is what the body then sees.
 *
 * Functions before their binding
 * ------------------------------
 * Every `$` or `#` function of a block is pre-declared, so bodies can call
 * each other in any order. Its own namespace, though, still sees the name
 * only from its binding statement on: lookup() passes over it before then,
 * so `$ a = b()` before `$ b = () { ... }` is "used before its definition"
 * (from the scan below), and an inner block that binds the same name
 * earlier, and ends before the function is bound, shadows nothing. A use
 * from a nested function's body is not bound by that order, since the
 * function's value is its literal, known before the block runs; that is
 * what lets mutual recursion work.
 *
 * Use before definition
 * ---------------------
 * When a lookup fails, the pass looks through the remaining statements of
 * every enclosing block (from the current statement on) for a binding of
 * the name; each block is indexed by name the first time, so this stays
 * linear however many lookups fail. Finding one turns "undefined name"
 * into "used before its
 * definition", which is the more useful message for `$ x = x + 1` or for a
 * function that names a `#` constant declared after it. When the later
 * binding is outside the current function and would be a capture even
 * once declared (a `$` or `~` value), the capture is reported instead,
 * since moving the binding up would not help.
 *
 * Depth
 * -----
 * The parser bounds bracket nesting but not the length of a left-folded
 * operator chain, and such a chain is as deep as it is long. The walk
 * counts its depth and stops at RESOLVE_MAX_DEPTH with one "nesting too
 * deep to check" diagnostic; the checker gives the node where the walk
 * stopped TYPE_ERROR (RESOLVE_F_TOO_DEEP) without a second message.
 */

#include "types/scope.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "base/map.h"
#include "modules/loader.h"
#include "syntax/parser.h"
#include "types/scope_internal.h"
#include "types/types.h"

/* Recursion depth at which the walk stops. See "Depth" above. */
constexpr uint32_t RESOLVE_MAX_DEPTH = 2000;

/* Values of resolver_t.predeclared. */
enum : uint8_t {
    NOT_PREDECLARED = 0,

    /* Pre-declared, and its statement not reached yet. */
    PREDECLARED = 1,

    /* Pre-declared, and its statement reached: its own namespace may use it. */
    BOUND = 2,

    /* Bit: pre-declared over an outer binding; report when its statement is reached. */
    PREDECLARED_SHADOW = 1u << 2,
};

/*
 * One lexical scope.
 *
 * `names` maps a name to its symbol id, stored as (void *)(uintptr_t)id.
 * `block` and `cur` let a failed lookup scan the statements after the
 * current one (see "Use before definition"). Scopes are allocated one by
 * one from the arena, so a pointer to one stays valid after it is popped.
 */
#include "types/scope_internal.h"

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
    case AST_EFFECT:
        return "effects are not supported yet in check v0";
    case AST_CLOSURE:
        return "closures are not supported yet in check v0";
    case AST_ERR_RETURN:
        return "'!' error returns are not supported yet in check v0";
    case AST_ARM_DOLLAR:
    case AST_ARM_BANG:
    case AST_ARM_PERCENT:
        return "typed match arms ('$', '!', '%') are not supported yet in check v0";
    case AST_BINARY:
        return node->op == TOK_DOT_DOT ? "'..' ranges are only supported as a for-in iterable"
                                       : nullptr;
    case AST_CALL: {
        const ast_node_t *callee = ast_get(ast, node->a);
        if (callee == nullptr || callee->kind == AST_IDENT || callee->kind == AST_ERROR ||
            callee->kind == AST_FIELD) {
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
static bool in_namespace(const resolver_t *r, str_t name, symbol_id_t *out) {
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
            return sym->fn_value != NODE_NONE || sym->kind == BIND_HASH ||
                           sym->kind == BIND_MODULE
                       ? LOOKUP_OUTER
                       : LOOKUP_CAPTURE;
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
static symbol_id_t declare_sym(resolver_t *r, node_id_t name_node, node_id_t decl,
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

static symbol_id_t declare(resolver_t *r, node_id_t name_node, node_id_t decl, bind_kind_t kind,
                           node_id_t fn_value) {
    return declare_sym(r, name_node, decl, kind, fn_value, nullptr);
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
        if (stmt == nullptr || (stmt->kind != AST_DOLLAR_BIND && stmt->kind != AST_TILDE_BIND &&
                                stmt->kind != AST_HASH_BIND)) {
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
        const ast_node_t *init = ast_get(r->ast, ast_get(r->ast, entry->at->item)->b);
        bool function =
            stmt->kind != AST_TILDE_BIND && init != nullptr && init->kind == AST_FUNCTION;
        bool usable = scope->fn == r->fn->fn || stmt->kind == AST_HASH_BIND || function;
        return usable ? LATER_USABLE : LATER_CAPTURE;
    }
    return LATER_NONE;
}

/* Reports the capture of `name` at `at`: a read, or a write when `assign`. */
void sc_report_capture(resolver_t *r, node_id_t at, str_t name, bool assign) {
    if (assign) {
        REPORT(r, at,
               "cannot assign to '%.*s' here: it is bound outside this function, and functions "
               "are closed",
               STR_ARG(name));
    } else {
        REPORT(r, at,
               "'%.*s' is bound outside this function: functions are closed, so pass it in as "
               "an argument",
               STR_ARG(name));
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
    case LOOKUP_OUTER:
        if (r->out->symbols.items[symbol].kind == BIND_MODULE) {
            REPORT(r, id, "'%.*s' is a module; use '%.*s.<name>'",
                   STR_ARG(name), STR_ARG(name));
        } else {
            r->out->symbol_of[id] = symbol;
        }
        break;
    case LOOKUP_CAPTURE:
        sc_report_capture(r, id, name, false);
        break;
    case LOOKUP_MISSING:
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

void sc_resolve_expr(resolver_t *r, node_id_t id);
void sc_resolve_stmts(resolver_t *r, node_id_t block);
void sc_predeclare_functions(resolver_t *r, node_id_t block);
void *sc_alloc_filled(arena_t *arena, size_t count, size_t size, int fill);
const char *sc_fn_label(resolver_t *r, const fn_info_t *info);


/*
 * Resolves the function literal `id` as a function of its own, bound to
 * `name` (empty when it is not a binding's initializer). When `method_shape`
 * is not SHAPE_NONE, reserves slot 0 for the implicit receiver `.` and
 * enables receiver expressions inside the method body.
 */
void sc_resolve_function_or_method(resolver_t *r, node_id_t id, str_t name,
                                       shape_id_t method_shape) {
    const ast_node_t *node = ast_get(r->ast, id);
    if (!sc_enter(r, id)) {
        return;
    }
    bool is_method = method_shape != SHAPE_NONE;
    str_t full_name = name;
    if (is_method && (size_t)method_shape < r->out->shapes.len) {
        str_t sname = r->out->shapes.items[method_shape].name;
        size_t len = sname.len + 1 + name.len;
        char *buf = arena_alloc(r->arena, len + 1);
        if (buf == nullptr) {
            sc_set_oom(r);
            sc_leave(r);
            return;
        }
        memcpy(buf, sname.ptr, sname.len);
        buf[sname.len] = '.';
        memcpy(buf + sname.len + 1, name.ptr, name.len);
        buf[len] = '\0';
        full_name = (str_t){.ptr = buf, .len = len};
    }

    fn_info_t info = {
        .node = id,
        .body = node->a,
        .name = full_name,
        .is_method = is_method,
        .shape = method_shape,
        .recv_sym = SYMBOL_NONE,
    };
    sc_subtree_range(r, id, &info.lo, &info.hi);
    uint32_t index = (uint32_t)r->out->fns.len;
    if (r->out->oom || !array_push(r->arena, &r->out->fns, info)) {
        sc_set_oom(r);
        sc_leave(r);
        return;
    }
    r->out->fn_index[id] = index;

    fn_ctx_t ctx = {.fn = id, .loop = NODE_NONE, .bare_return = NODE_NONE, .shape = method_shape};
    fn_ctx_t *outer_fn = r->fn;
    r->fn = &ctx;
    /* A function bound in unreachable code can still be called. */
    uint32_t outer_dead = r->dead;
    r->dead = 0;
    scope_t *scope = sc_push_scope(r, node->a, false);
    uint32_t nparams = 0;
    symbol_id_t recv_sym = SYMBOL_NONE;
    if (scope != nullptr) {
        if (is_method) {
            if (r->out->symbols.len >= (size_t)SYMBOL_NONE) {
                sc_set_oom(r);
            } else {
                recv_sym = (symbol_id_t)r->out->symbols.len;
                symbol_t rsym = {
                    .name = str_from_cstr("."),
                    .decl = id,
                    .fn = id,
                    .fn_value = NODE_NONE,
                    .slot = {.scope = scope->id, .index = ctx.nslots++},
                    .kind = BIND_DOLLAR,
                    .global = false,
                };
                if (!array_push(r->arena, &r->out->symbols, rsym)) {
                    sc_set_oom(r);
                    recv_sym = SYMBOL_NONE;
                }
            }
        }
        node_list_t params = ast_kids(r->ast, id);
        for (uint32_t i = 0; i < params.len; i++) {
            nparams++;
            const ast_node_t *param = ast_get(r->ast, params.items[i]);
            if (param == nullptr || param->kind != AST_IDENT) {
                continue;
            }
            /* A repeated parameter name is reported as a redeclaration. */
            (void)declare(r, params.items[i], params.items[i], BIND_PARAM, NODE_NONE);
        }
        const ast_node_t *body = ast_get(r->ast, node->a);
        if (body != nullptr && body->kind == AST_BLOCK) {
            sc_resolve_stmts(r, node->a);
        } else {
            ctx.cut = true;
        }
        sc_pop_scope(r, scope);
    }
    r->fn = outer_fn;
    r->dead = outer_dead;

    /*
     * A bare `^`, or reaching the end, is "none" in a function that also
     * returns values, which makes it option-shaped, as a `!` makes it
     * result-shaped. A plain method with no `^` at all falls off and returns
     * its receiver `.`, which sc_report_option_shape() leaves alone.
     */
    bool falls_off = sc_walked_completes(r, node->a);
    bool option = sc_report_option_shape(r, &ctx, index, falls_off);
    fn_info_t *done = &r->out->fns.items[index];
    done->nslots = ctx.nslots;
    done->nparams = nparams;
    done->recv_sym = recv_sym;
    done->falls_off = falls_off;
    done->return_unsupported = sc_fn_return_unsupported(&ctx, falls_off, option);
    sc_leave(r);
}

void sc_resolve_function(resolver_t *r, node_id_t id, str_t name) {
    sc_resolve_function_or_method(r, id, name, SHAPE_NONE);
}

/*
 * Reports a literal that type_check_literal() rejects. `negated` is true for
 * the direct operand of a unary minus; see type_check_literal().
 */
static void resolve_literal(resolver_t *r, node_id_t id, bool negated) {
    const ast_node_t *node = ast_get(r->ast, id);
    type_id_t type = TYPE_ERROR;
    literal_status_t status = type_check_literal(r->ast, id, negated, &type);
    uint32_t token = node->kind == AST_TAGGED ? node->last_token : node->first_token;
    str_t text = ast_token_text(r->ast, token);
    /* Mirrors type_check_literal(): `negated` does not apply to unsigned types. */
    bool negative =
        ((node->flags & AST_F_NEGATIVE) != 0) != (negated && !type_is_unsigned_int(type));
    const char *minus = negative ? "-" : "";
    char name[32];
    type_name(nullptr, type, name, sizeof name);
    switch (status) {
    case LITERAL_OK:
    case LITERAL_NOT_NUMBER:
        break;
    case LITERAL_UNKNOWN_TAG: {
        str_t tag = ast_node_text(r->ast, node->a);
        REPORT(r, id, "unknown width tag '%.*s'", STR_ARG(tag));
        break;
    }
    case LITERAL_NO_DIGITS:
        REPORT(r, id, "integer literal '%.*s' has no digits", STR_ARG(text));
        break;
    case LITERAL_BAD_DIGIT:
        REPORT(r, id, "invalid digit in integer literal '%.*s'", STR_ARG(text));
        break;
    case LITERAL_FLOAT_TO_INT:
        REPORT(r, id, "float literal '%s%.*s' cannot have integer type %s", minus, STR_ARG(text),
               name);
        break;
    case LITERAL_OUT_OF_RANGE:
        /* Its range depends on the type it adopts; the checker reports it. */
        if (type_literal_range_deferred(r->ast, id, negated)) {
            break;
        }
        REPORT(r, id, "literal '%s%.*s' is out of range for %s", minus, STR_ARG(text), name);
        break;
    }
}

/*
 * Reports the unary `node` (`id`) written before the width-tagged literal
 * `operand`, as in `-<i32> 32`: the sign belongs after the tag, and `!`
 * cannot apply to a tagged number. The node is flagged RESOLVE_F_REJECTED.
 */
static void report_unary_tag(resolver_t *r, node_id_t id, const ast_node_t *node,
                             const ast_node_t *operand) {
    r->out->flags[id] |= RESOLVE_F_REJECTED;
    if (node->op != TOK_MINUS) {
        REPORT(r, id, "a width tag cannot follow a unary '!'");
        return;
    }
    str_t tag = ast_node_text(r->ast, operand->a);
    str_t digits = ast_token_text(r->ast, operand->last_token);
    type_id_t type = TYPE_ERROR;
    literal_status_t status = type_check_literal(r->ast, node->a, true, &type);
    /* The suggestion has the sign the whole expression has: `-<i8> -1` is `<i8> 1`. */
    bool minus = (operand->flags & AST_F_NEGATIVE) == 0;
    if (status == LITERAL_UNKNOWN_TAG) {
        REPORT(r, id, "unknown width tag '%.*s'", STR_ARG(tag));
        return;
    }
    if (status == LITERAL_OK && !(minus && type_is_unsigned_int(type))) {
        REPORT(r, id, "a width tag cannot follow a unary '-': write '<%.*s> %s%.*s'", STR_ARG(tag),
               minus ? "-" : "", STR_ARG(digits));
        return;
    }
    if (type_is_unsigned_int(type) && (minus || status == LITERAL_OUT_OF_RANGE)) {
        /* `<ui8> -5` would be out of range, and `-<ui8> -5` came from a negative tag. */
        REPORT(r, id, "a width tag cannot follow a unary '-', and %.*s has no negative values",
               STR_ARG(tag));
        return;
    }
    if (status == LITERAL_OUT_OF_RANGE) {
        REPORT(r, id, "a width tag cannot follow a unary '-', and %s%.*s is out of range for %.*s",
               minus ? "-" : "", STR_ARG(digits), STR_ARG(tag));
        return;
    }
    REPORT(r, id, "a width tag cannot follow a unary '-'");
}


void sc_resolve_expr(resolver_t *r, node_id_t id) {
    const ast_node_t *node = ast_get(r->ast, id);
    if (node == nullptr || r->out->oom) {
        return;
    }
    const char *unsupported = resolve_unsupported(r->ast, id);
    if (unsupported != nullptr) {
        REPORT(r, id, "%s", unsupported);
        return;
    }
    if (node->kind == AST_FUNCTION) {
        sc_resolve_function(r, id, (str_t){0});
        return;
    }
    if (!sc_enter(r, id)) {
        return;
    }
    switch (node->kind) {
    case AST_IDENT:
        sc_resolve_use(r, id);
        break;
    case AST_NUMBER:
    case AST_TAGGED:
        resolve_literal(r, id, false);
        break;
    case AST_STRING: {
        string_status_t st = type_decode_string(r->arena, r->ast, id, nullptr);
        if (st == STRING_INTERPOLATION) {
            sc_resolve_interp_string(r, id);
        }
        break;
    }
    case AST_LIST: {
        node_list_t elems = ast_kids(r->ast, id);
        for (uint32_t i = 0; i < elems.len; i++) {
            sc_resolve_expr(r, elems.items[i]);
        }
        break;
    }
    case AST_INDEX:
        sc_resolve_expr(r, node->a);
        if (node->b != NODE_NONE) {
            sc_resolve_expr(r, node->b);
        } else if ((node->flags & AST_F_APPEND) != 0) {
            REPORT(r, id, "empty '[]' index is only allowed as an append assignment target");
        }
        break;
    case AST_CAST:
        if ((node->flags & AST_F_KNOWN_WIDTH) == 0) {
            str_t tag = ast_node_text(r->ast, node->a);
            REPORT(r, id, "unknown width tag '%.*s'", STR_ARG(tag));
        }
        sc_resolve_expr(r, node->b);
        break;
    case AST_UNARY: {
        const ast_node_t *operand = ast_get(r->ast, node->a);
        if ((node->op == TOK_MINUS || node->op == TOK_BANG) && operand != nullptr &&
            operand->kind == AST_TAGGED) {
            report_unary_tag(r, id, node, operand);
        } else if (node->op == TOK_MINUS && operand != nullptr && operand->kind == AST_NUMBER) {
            /* `-` on a literal is part of the literal's range: -9223372036854775808. */
            resolve_literal(r, node->a, true);
        } else {
            sc_resolve_expr(r, node->a);
        }
        break;
    }
    case AST_GROUP:
        sc_resolve_expr(r, node->a);
        break;
    case AST_BINARY:
        sc_resolve_expr(r, node->a);
        sc_resolve_expr(r, node->b);
        break;
    case AST_FIELD: {
        const ast_node_t *base = ast_get(r->ast, node->a);
        if (base != nullptr && base->kind == AST_IDENT && r->mods != nullptr) {
            str_t bname = sc_ident_name(r->ast, node->a);
            symbol_id_t bsym = SYMBOL_NONE;
            lookup_t lk = sc_lookup(r, bname, &bsym);
            if ((lk == LOOKUP_FOUND || lk == LOOKUP_OUTER) &&
                r->out->symbols.items[bsym].kind == BIND_MODULE) {
                uint32_t tmod = r->out->symbols.items[bsym].mod_id;
                str_t mname = sc_ident_name(r->ast, node->b);
                if (tmod < r->mods->modules.len && r->mods->modules.items[tmod].is_virtual_runtime) {
                    REPORT(r, id, "runtime functions must be called directly");
                    break;
                }
                void *raw = nullptr;
                if (tmod < r->mods->modules.len && r->mod_exports != nullptr &&
                    map_lookup(&r->mod_exports[tmod], mname, &raw) && raw != nullptr) {
                    const mod_export_t *exp = raw;
                    if (exp->is_shape) {
                        REPORT(r, id, "'%.*s.%.*s' is a shape, not a value",
                               STR_ARG(bname), STR_ARG(mname));
                        break;
                    }
                    const symbol_t *esym = &r->out->symbols.items[exp->sym];
                    if (r->fn->fn != 0 && esym->fn_value == NODE_NONE && esym->kind != BIND_HASH) {
                        sc_report_capture(r, id, mname, false);
                        break;
                    }
                    r->out->symbol_of[id] = exp->sym;
                    r->out->flags[id] |= RESOLVE_F_MOD_REF;
                } else {
                    REPORT(r, node->b, "module '%.*s' does not export '%.*s'",
                           STR_ARG(bname), STR_ARG(mname));
                }
                break;
            }
        }
        sc_resolve_expr(r, node->a);
        break;
    }
    case AST_RECEIVER:
        if (r->fn->shape == SHAPE_NONE) {
            REPORT(r, id, "'.' can only be used inside a method");
        } else {
            r->out->shape_of[id] = r->fn->shape;
        }
        break;
    case AST_NAMED_STRUCT:
        sc_resolve_named_struct(r, id, node);
        break;
    case AST_CALL: {
        const ast_node_t *callee = ast_get(r->ast, node->a);
        node_list_t args = ast_kids(r->ast, id);
        if (callee != nullptr && callee->kind == AST_FIELD && r->mods != nullptr) {
            const ast_node_t *base = ast_get(r->ast, callee->a);
            if (base != nullptr && base->kind == AST_IDENT) {
                str_t bname = sc_ident_name(r->ast, callee->a);
                symbol_id_t bsym = SYMBOL_NONE;
                lookup_t lk = sc_lookup(r, bname, &bsym);
                if ((lk == LOOKUP_FOUND || lk == LOOKUP_OUTER) &&
                    r->out->symbols.items[bsym].kind == BIND_MODULE) {
                    uint32_t tmod = r->out->symbols.items[bsym].mod_id;
                    str_t mname = sc_ident_name(r->ast, callee->b);
                    if (tmod < r->mods->modules.len &&
                        r->mods->modules.items[tmod].is_virtual_runtime) {
                        if (str_eq_cstr(mname, "print_value")) {
                            r->out->flags[id] |= RESOLVE_F_BUILTIN_PRINT;
                            if (args.len != 1) {
                                REPORT(r, id, "'runtime.print_value' takes 1 argument, but %" PRIu32 " %s given",
                                       args.len, args.len == 1 ? "was" : "were");
                            }
                        } else if (str_eq_cstr(mname, "sleep_ms")) {
                            r->out->flags[id] |= RESOLVE_F_SLEEP_MS;
                            if (args.len != 1) {
                                REPORT(r, id, "'runtime.sleep_ms' takes 1 argument, but %" PRIu32 " %s given",
                                       args.len, args.len == 1 ? "was" : "were");
                            }
                        } else if (str_eq_cstr(mname, "now_ms")) {
                            r->out->flags[id] |= RESOLVE_F_NOW_MS;
                            if (args.len != 0) {
                                REPORT(r, id, "'runtime.now_ms' takes 0 arguments, but %" PRIu32 " %s given",
                                       args.len, args.len == 1 ? "was" : "were");
                            }
                        } else {
                            REPORT(r, callee->b, "module 'runtime' has no function '%.*s'",
                                   STR_ARG(mname));
                        }
                        for (uint32_t i = 0; i < args.len; i++) {
                            sc_resolve_expr(r, args.items[i]);
                        }
                        break;
                    }
                    void *raw = nullptr;
                    if (tmod < r->mods->modules.len && r->mod_exports != nullptr &&
                        map_lookup(&r->mod_exports[tmod], mname, &raw) && raw != nullptr) {
                        const mod_export_t *exp = raw;
                        if (exp->is_shape) {
                            REPORT(r, node->a, "'%.*s.%.*s' is a shape, not a function",
                                   STR_ARG(bname), STR_ARG(mname));
                        } else {
                            r->out->symbol_of[node->a] = exp->sym;
                            r->out->flags[node->a] |= RESOLVE_F_MOD_REF;
                        }
                    } else {
                        REPORT(r, callee->b, "module '%.*s' does not export '%.*s'",
                               STR_ARG(bname), STR_ARG(mname));
                    }
                    for (uint32_t i = 0; i < args.len; i++) {
                        sc_resolve_expr(r, args.items[i]);
                    }
                    break;
                }
            }
        }
        sc_resolve_expr(r, node->a);
        for (uint32_t i = 0; i < args.len; i++) {
            sc_resolve_expr(r, args.items[i]);
        }
        break;
    }
    default:
        if (node->kind == AST_ERROR) {
            r->out->has_errors = true;
        }
        break;
    }
    sc_leave(r);
}

/* True when `name` is SCREAMING_SNAKE_CASE: A-Z first, then A-Z, 0-9, or `_`. */
bool sc_screaming_snake(str_t name) {
    if (name.len == 0 || name.ptr[0] < 'A' || name.ptr[0] > 'Z') {
        return false;
    }
    for (size_t i = 1; i < name.len; i++) {
        char c = name.ptr[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_')) {
            return false;
        }
    }
    return true;
}

/*
 * The first node of expression `id` that is not known at compile time, or
 * NODE_NONE. A `#` value may use literals, `|` and `_`, other `#`
 * constants, function literals, and operators, casts, and parentheses over
 * them. Nodes already diagnosed (unsupported, too deep, unresolved names,
 * error nodes) count as constant so they are not reported twice. A `#`
 * constant that was itself rejected is returned too: one built on it is
 * rejected as well (and reads like it), but sc_check_constant() reports only
 * the first.
 */
node_id_t sc_non_constant(const resolver_t *r, node_id_t id) {
    const ast_node_t *node = ast_get(r->ast, id);
    if (node == nullptr || (r->out->flags[id] & RESOLVE_F_TOO_DEEP) != 0 ||
        resolve_unsupported(r->ast, id) != nullptr) {
        return NODE_NONE;
    }
    switch (node->kind) {
    case AST_NUMBER:
    case AST_TAGGED:
    case AST_TRUE:
    case AST_FALSE:
    case AST_FUNCTION:
    case AST_ERROR:
        return NODE_NONE;
    case AST_STRING:
        return (r->out->interp_of != nullptr && r->out->interp_of[id] != nullptr) ? id : NODE_NONE;
    case AST_GROUP:
    case AST_UNARY:
        return sc_non_constant(r, node->a);
    case AST_CAST:
        return sc_non_constant(r, node->b);
    case AST_BINARY: {
        node_id_t left = sc_non_constant(r, node->a);
        return left != NODE_NONE ? left : sc_non_constant(r, node->b);
    }
    case AST_IDENT: {
        symbol_id_t symbol = r->out->symbol_of[id];
        if (symbol == SYMBOL_NONE) {
            return NODE_NONE;
        }
        const symbol_t *sym = &r->out->symbols.items[symbol];
        if (sym->kind != BIND_HASH) {
            return id;
        }
        /*
         * A value `#` is checked before anything can read it; a function
         * `#` may be read (from a body) before its binding, and is valid.
         */
        const ast_node_t *decl = ast_get(r->ast, sym->decl);
        const ast_node_t *value = decl != nullptr ? ast_get(r->ast, decl->b) : nullptr;
        bool valid = (r->out->flags[sym->decl] & RESOLVE_F_CONSTANT) != 0 ||
                     (value != nullptr && value->kind == AST_FUNCTION);
        return valid ? NODE_NONE : id;
    }
    default:
        return id;
    }
}

/*
 * Reports a `#` bind item `item` whose name or value breaks the constant
 * rules, and flags it RESOLVE_F_CONSTANT when its value is known at compile
 * time.
 */
void sc_check_constant(resolver_t *r, node_id_t item) {
    const ast_node_t *node = ast_get(r->ast, item);
    node_id_t name_node = node->a;
    node_id_t init = node->b;
    str_t name = sc_ident_name(r->ast, name_node);
    if (!sc_screaming_snake(name)) {
        REPORT(r, name_node, "'#' constant name '%.*s' must be SCREAMING_SNAKE_CASE",
               STR_ARG(name));
    }
    node_id_t bad = sc_non_constant(r, init);
    if (bad == NODE_NONE) {
        r->out->flags[item] |= RESOLVE_F_CONSTANT;
        return;
    }
    if (ast_get(r->ast, bad)->kind == AST_IDENT &&
        r->out->symbols.items[r->out->symbol_of[bad]].kind == BIND_HASH) {
        /* Built on a rejected `#`: that one was reported. */
        return;
    }
    if (ast_get(r->ast, bad)->kind == AST_IDENT) {
        str_t other = sc_ident_name(r->ast, bad);
        REPORT(r, bad,
               "'%.*s' is not a '#' constant: the value of '%.*s' must be known at compile "
               "time",
               STR_ARG(other), STR_ARG(name));
    } else {
        REPORT(r, bad,
               "the value of '#' constant '%.*s' must be known at compile time (literals, '#' "
               "constants, functions, operators, and casts)",
               STR_ARG(name));
    }
}

/* Resolves one item of a `$`, `~`, or `#` statement of kind `stmt_kind`. */
static void resolve_bind_item(resolver_t *r, ast_kind_t stmt_kind, node_id_t id) {
    const ast_node_t *item = ast_get(r->ast, id);
    if (item == nullptr || item->kind != AST_BIND_ITEM) {
        return;
    }
    const ast_node_t *init = ast_get(r->ast, item->b);
    const ast_node_t *name_node = ast_get(r->ast, item->a);
    if (name_node == nullptr || name_node->kind != AST_IDENT) {
        sc_resolve_expr(r, item->b);
        return;
    }
    str_t name = sc_ident_name(r->ast, item->a);

    if ((r->predeclared[id] & ~PREDECLARED_SHADOW) == PREDECLARED) {
        if ((r->predeclared[id] & PREDECLARED_SHADOW) != 0) {
            REPORT(r, item->a,
                   "'%.*s' is already declared outside this function (names cannot be shadowed)",
                   STR_ARG(name));
        }
        r->predeclared[id] = BOUND;
    }
    symbol_id_t target = SYMBOL_NONE;
    lookup_t found = stmt_kind == AST_TILDE_BIND ? sc_lookup(r, name, &target) : LOOKUP_MISSING;
    if (found == LOOKUP_FOUND || found == LOOKUP_OUTER) {
        /*
         * `~ name = value` on a name this namespace binds reassigns it; on
         * an outer function or constant, it is reported as assigning a `$`
         * or `#` binding.
         */
        if (init == nullptr) {
            REPORT(r, id, "binding requires an initializer");
            return;
        }
        sc_resolve_expr(r, item->b);
        /* Keep RESOLVE_F_ASSIGN even on rejection so check_bind_item() does
         * not fall through into new-binding checks and emit cascades. */
        r->out->flags[id] |= RESOLVE_F_ASSIGN;
        sc_resolve_assign_to(r, item->a, id, target);
        return;
    }
    if (found == LOOKUP_CAPTURE) {
        /*
         * `~` on a `$` or `~` bound outside the function would assign it,
         * which closed functions cannot do. The name is still declared as a
         * local below, so its later uses here do not report again.
         */
        sc_report_capture(r, item->a, name, true);
    }

    if (init == nullptr) {
        REPORT(r, id, "binding requires an initializer");
    } else if (init->kind == AST_FUNCTION) {
        sc_resolve_function(r, item->b, name);
    } else {
        sc_resolve_expr(r, item->b);
    }
    if (stmt_kind == AST_HASH_BIND && init != nullptr) {
        sc_check_constant(r, id);
    } else if (stmt_kind == AST_HASH_BIND && !sc_screaming_snake(name)) {
        REPORT(r, item->a, "'#' constant name '%.*s' must be SCREAMING_SNAKE_CASE",
               STR_ARG(name));
    }
    if (r->predeclared[id] != NOT_PREDECLARED) {
        return;
    }
    bind_kind_t kind = stmt_kind == AST_TILDE_BIND ? BIND_TILDE
                       : stmt_kind == AST_HASH_BIND ? BIND_HASH
                                                    : BIND_DOLLAR;
    node_id_t fn_value =
        (stmt_kind != AST_TILDE_BIND && init != nullptr && init->kind == AST_FUNCTION) ? item->b
                                                                                       : NODE_NONE;
    declare(r, item->a, id, kind, fn_value);
}

/* Resolves a block in a scope of its own. */
static void resolve_block(resolver_t *r, node_id_t id) {
    const ast_node_t *node = ast_get(r->ast, id);
    if (node == nullptr || node->kind != AST_BLOCK) {
        if (node != nullptr && node->kind == AST_ERROR) {
            r->out->has_errors = true;
        }
        if (r->dead == 0) {
            r->fn->cut = true;
        }
        return;
    }
    scope_t *scope = sc_push_scope(r, id, false);
    if (scope == nullptr) {
        return;
    }
    sc_resolve_stmts(r, id);
    sc_pop_scope(r, scope);
}


/* Resolves statement `id`. */
static void resolve_stmt(resolver_t *r, node_id_t id) {
    const ast_node_t *node = ast_get(r->ast, id);
    if (node == nullptr || r->out->oom) {
        return;
    }
    /* Unreachable code adds nothing to the function's returns. */
    bool live = r->dead == 0;
    if (node->kind == AST_ERR_RETURN) {
        if (r->fn->fn == 0) {
            REPORT(r, id, "'!' error return outside a function");
            return;
        }
        /* Result-shaped: see fn_info_t.return_unsupported. Reported as unsupported below. */
        r->fn->error_return = r->fn->error_return || live;
    }
    const char *unsupported = resolve_unsupported(r->ast, id);
    if (unsupported != nullptr) {
        REPORT(r, id, "%s", unsupported);
        if (live && (node->kind == AST_LOOP || node->kind == AST_SPAWN ||
                     node->kind == AST_JOIN || node->kind == AST_EFFECT)) {
            r->fn->cut = true;
        }
        return;
    }
    if (!sc_enter(r, id)) {
        return;
    }
    switch (node->kind) {
    case AST_IMPORT:
        if (!r->scope->file) {
            REPORT(r, id, "imports are only allowed at file scope");
        } else if (r->mods == nullptr) {
            REPORT(r, id, "imports require the module loader");
        }
        break;
    case AST_EXPORT:
        if (!r->scope->file) {
            REPORT(r, id, "exports are only allowed at file scope");
        } else if (r->mods == nullptr) {
            REPORT(r, id, "export requires the module loader");
        }
        break;
    case AST_PERCENT_SHAPE:
    case AST_AT_SHAPE:
        sc_resolve_shape_block(r, id, node);
        break;
    case AST_RETURN:
        /*
         * `^ value` returns; a bare `^` (a == NODE_NONE) returns unit, or
         * "none" in a function that also has a `^ value` (see
         * sc_report_option_shape()).
         */
        if (!live) {
            /* Unreachable: not one of the function's returns. */
            r->fn->dead_value_return = r->fn->dead_value_return || node->a != NODE_NONE;
        } else if (node->a == NODE_NONE) {
            r->fn->bare_return = r->fn->bare_return == NODE_NONE ? id : r->fn->bare_return;
        } else {
            r->fn->value_return = true;
        }
        sc_resolve_expr(r, node->a);
        break;
    case AST_EXPR_STMT:
        sc_resolve_expr(r, node->a);
        break;
    case AST_TILDE_BIND:
    case AST_DOLLAR_BIND:
    case AST_HASH_BIND: {
        node_list_t items = ast_kids(r->ast, id);
        for (uint32_t i = 0; i < items.len; i++) {
            resolve_bind_item(r, node->kind, items.items[i]);
        }
        break;
    }
    case AST_ASSIGN: {
        const ast_node_t *target = ast_get(r->ast, node->a);
        if (target != nullptr && (target->kind == AST_FIELD || target->kind == AST_RECEIVER ||
                                  target->kind == AST_INDEX)) {
            sc_resolve_field_assign(r, node);
            break;
        }
        sc_resolve_expr(r, node->b);
        if (target != nullptr && target->kind == AST_IDENT) {
            str_t name = sc_ident_name(r->ast, node->a);
            symbol_id_t symbol = SYMBOL_NONE;
            switch (sc_lookup(r, name, &symbol)) {
            case LOOKUP_FOUND:
                sc_resolve_assign_to(r, node->a, node->a, symbol);
                break;
            case LOOKUP_OUTER:
                /* An outer function or constant: `$` or `#`, so this reports. */
                sc_resolve_assign_to(r, node->a, node->a, symbol);
                break;
            case LOOKUP_CAPTURE:
                sc_report_capture(r, node->a, name, true);
                break;
            case LOOKUP_MISSING:
                sc_report_missing(r, node->a, name, true);
                break;
            }
        }
        break;
    }
    case AST_IF:
    case AST_ELSE:
        sc_resolve_expr(r, node->a);
        resolve_block(r, node->b);
        break;
    case AST_BREAK:
        if (r->fn->loops == 0) {
            REPORT(r, id, "'<' (break) outside a loop");
        } else if (live) {
            r->reach[r->fn->loop] |= REACH_BREAKS;
        }
        break;
    case AST_CONTINUE:
        if (r->fn->loops == 0) {
            REPORT(r, id, "'>' (continue) outside a loop");
        }
        break;
    case AST_LOOP: {
        if (node->a != NODE_NONE) {
            /* For-in loop: allow `a..b` directly in `node->b` (nowhere else). */
            const ast_node_t *iter = ast_get(r->ast, node->b);
            if (iter != nullptr && iter->kind == AST_BINARY && iter->op == TOK_DOT_DOT) {
                sc_resolve_expr(r, iter->a);
                sc_resolve_expr(r, iter->b);
            } else {
                sc_resolve_expr(r, node->b);
            }
            node_id_t outer_loop = r->fn->loop;
            r->fn->loops++;
            r->fn->loop = id;
            scope_t *body_scope = sc_push_scope(r, node->c, false);
            if (body_scope != nullptr) {
                const ast_node_t *var_node = ast_get(r->ast, node->a);
                if (var_node != nullptr && var_node->kind == AST_IDENT) {
                    (void)declare(r, node->a, node->a, BIND_DOLLAR, NODE_NONE);
                }
                sc_resolve_stmts(r, node->c);
                sc_pop_scope(r, body_scope);
            }
            r->fn->loop = outer_loop;
            r->fn->loops--;
            break;
        }
        sc_resolve_expr(r, node->b);
        node_id_t outer_loop = r->fn->loop;
        r->fn->loops++;
        r->fn->loop = id;
        resolve_block(r, node->c);
        r->fn->loop = outer_loop;
        r->fn->loops--;
        break;
    }
    case AST_MATCH: {
        sc_resolve_expr(r, node->a);
        node_list_t arms = ast_kids(r->ast, id);
        if (arms.len == 0) {
            REPORT(r, id, "a match needs at least one arm");
        }
        node_id_t default_arm = NODE_NONE;
        bool saw_true = false;
        bool saw_false = false;
        for (uint32_t i = 0; i < arms.len; i++) {
            const ast_node_t *arm = ast_get(r->ast, arms.items[i]);
            if (arm == nullptr) {
                continue;
            }
            if (default_arm != NODE_NONE) {
                if (i == default_arm + 1) {
                    REPORT(r, arms.items[i],
                           "unreachable code: nothing after the ':' arm on line %" PRIu32
                           " can run",
                           sc_node_line(r->ast, arms.items[default_arm]));
                }
                r->out->flags[arms.items[i]] |= RESOLVE_F_UNREACHABLE;
                r->dead++;
                const char *arm_unsupported = resolve_unsupported(r->ast, arms.items[i]);
                if (arm_unsupported == nullptr) {
                    if (arm->kind == AST_ARM_COND) {
                        node_list_t conds = ast_kids(r->ast, arms.items[i]);
                        for (uint32_t j = 0; j < conds.len; j++) {
                            sc_resolve_expr(r, conds.items[j]);
                        }
                    }
                    resolve_block(r, arm->a);
                }
                r->dead--;
                continue;
            }
            if (arm->kind == AST_ERROR) {
                r->out->has_errors = true;
                if (live) {
                    r->fn->cut = true;
                }
                continue;
            }
            const char *arm_unsupported = resolve_unsupported(r->ast, arms.items[i]);
            if (arm_unsupported != nullptr) {
                REPORT(r, arms.items[i], "%s", arm_unsupported);
                if (live) {
                    r->fn->cut = true;
                }
                continue;
            }
            bool dup_bool = (arm->kind == AST_ARM_PIPE && saw_true) ||
                            (arm->kind == AST_ARM_FALSE && saw_false);
            if (dup_bool) {
                REPORT(r, arms.items[i], "unreachable code: duplicate '%s' arm",
                       arm->kind == AST_ARM_PIPE ? "|" : "_");
                r->out->flags[arms.items[i]] |= RESOLVE_F_UNREACHABLE;
                r->dead++;
                resolve_block(r, arm->a);
                r->dead--;
                continue;
            }
            if (arm->kind == AST_ARM_PIPE) {
                saw_true = true;
            } else if (arm->kind == AST_ARM_FALSE) {
                saw_false = true;
            } else if (arm->kind == AST_ARM_COLON) {
                default_arm = i;
            }
            if (arm->kind == AST_ARM_COND) {
                node_list_t conds = ast_kids(r->ast, arms.items[i]);
                for (uint32_t j = 0; j < conds.len; j++) {
                    sc_resolve_expr(r, conds.items[j]);
                }
            }
            resolve_block(r, arm->a);
        }
        break;
    }
    default:
        if (node->kind == AST_ERROR) {
            r->out->has_errors = true;
            if (live) {
                r->fn->cut = true;
            }
        }
        break;
    }
    sc_leave(r);
}

/* True when `stmt` may follow `prev` as an else: `prev` is `?` or `: cond`. */
static bool else_may_follow(const ast_node_t *prev) {
    return prev != nullptr &&
           (prev->kind == AST_IF || (prev->kind == AST_ELSE && prev->a != NODE_NONE));
}

/*
 * Resolves the statements of `block` in the current scope, and finds
 * where they stop being reachable (see "Reachability" in types/scope.h):
 * after the first statement that cannot complete, the rest of the block is
 * unreachable code, reported at its first statement and resolved silently.
 * Records in `reach` whether control can reach the end of the block.
 *
 * An if / else chain is a `?` statement and the `:` statements after it;
 * whether it can complete is known at its last link, from the blocks of
 * all its links. Each block's own walk recorded that already, so nothing
 * is walked twice.
 */
void sc_resolve_stmts(resolver_t *r, node_id_t block) {
    sc_predeclare_functions(r, block);
    node_list_t stmts = ast_kids(r->ast, block);
    /* The statement after which nothing runs, once found. */
    node_id_t stop = NODE_NONE;
    /* The `?` of the if / else chain being walked, and whether a block of it completes. */
    node_id_t chain = NODE_NONE;
    bool chain_completes = false;
    /* True from the first unreachable statement on. */
    bool quiet = false;
    for (uint32_t i = 0; i < stmts.len && !r->out->oom; i++) {
        r->scope->cur = i;
        node_id_t id = stmts.items[i];
        const ast_node_t *stmt = ast_get(r->ast, id);
        if (stop != NODE_NONE && !quiet) {
            /* The first unreachable statement: report it, then go quiet. */
            sc_report_unreachable(r, id, stop);
            r->out->flags[id] |= RESOLVE_F_UNREACHABLE;
            quiet = true;
            r->dead++;
        }
        const ast_node_t *prev = i > 0 ? ast_get(r->ast, stmts.items[i - 1]) : nullptr;
        bool links = stmt != nullptr && stmt->kind == AST_ELSE && else_may_follow(prev);
        if (stmt != nullptr && stmt->kind == AST_ELSE && !links) {
            REPORT(r, id, "':' else must follow a '?' or a conditional ':'");
        }
        resolve_stmt(r, id);
        if (stop != NODE_NONE || stmt == nullptr) {
            continue;
        }
        switch (stmt->kind) {
        case AST_RETURN:
            stop = id;
            break;
        case AST_ERR_RETURN:
            /* Outside a function a `!` was reported and leaves nothing. */
            stop = r->fn->fn != 0 ? id : NODE_NONE;
            break;
        case AST_BREAK:
        case AST_CONTINUE:
            /* Outside a loop it was reported and leaves nothing. */
            stop = r->fn->loops > 0 ? id : NODE_NONE;
            break;
        case AST_IF:
        case AST_ELSE: {
            if (stmt->kind == AST_IF || !links) {
                chain = stmt->kind == AST_IF ? id : NODE_NONE;
                chain_completes = false;
            }
            chain_completes = chain_completes || sc_walked_completes(r, stmt->b);
            const ast_node_t *next = i + 1 < stmts.len ? ast_get(r->ast, stmts.items[i + 1]) : nullptr;
            bool continues = next != nullptr && next->kind == AST_ELSE && else_may_follow(stmt);
            if (!continues && chain != NODE_NONE && stmt->kind == AST_ELSE &&
                stmt->a == NODE_NONE && !chain_completes) {
                stop = chain;
            }
            break;
        }
        case AST_MATCH:
            if (!sc_match_completes(r, id)) {
                stop = id;
            }
            break;
        case AST_LOOP:
            if (!sc_loop_completes(r, stmt, id)) {
                stop = id;
            }
            break;
        default:
            break;
        }
    }
    if (quiet) {
        r->dead--;
    }
    r->reach[block] = REACH_WALKED | (stop == NODE_NONE ? REACH_COMPLETES : 0);
}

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
        if (stmt == nullptr || (stmt->kind != AST_DOLLAR_BIND && stmt->kind != AST_TILDE_BIND &&
                                stmt->kind != AST_HASH_BIND)) {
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
                !map_has(&earlier, name) && !in_namespace(r, name, nullptr)) {
                bind_kind_t kind = stmt->kind == AST_HASH_BIND ? BIND_HASH : BIND_DOLLAR;
                bool shadow = false;
                if (declare_sym(r, item->a, id, kind, item->b, &shadow) != SYMBOL_NONE) {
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

    out.fns.items[0].nslots = main_fn.nslots;
    out.fns.items[0].falls_off = sc_walked_completes(&r, 0);
    bool main_option = sc_report_option_shape(&r, &main_fn, 0, out.fns.items[0].falls_off);
    out.fns.items[0].return_unsupported =
        sc_fn_return_unsupported(&main_fn, out.fns.items[0].falls_off, main_option);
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

    fn_info_t main_info = {.node = 0, .body = 0, .lo = 0, .hi = (node_id_t)(n - 1), .shape = SHAPE_NONE, .recv_sym = SYMBOL_NONE};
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
    out.fns.items[0].nslots = main_fn.nslots;
    out.fns.items[0].falls_off = sc_walked_completes(&r, 0);
    bool main_option = sc_report_option_shape(&r, &main_fn, 0, out.fns.items[0].falls_off);
    out.fns.items[0].return_unsupported =
        sc_fn_return_unsupported(&main_fn, out.fns.items[0].falls_off, main_option);
    return out;
}
