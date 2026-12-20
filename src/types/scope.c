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
typedef struct scope_t {
    /* Enclosing scope, or NULL for the file scope. */
    struct scope_t *parent;

    /* Name -> symbol id declared directly in this scope. */
    map_t names;

    /* The AST_FUNCTION whose frame this scope's bindings live in; 0 for <main>. */
    node_id_t fn;

    /* The block (or file) whose statements this scope holds, or NODE_NONE. */
    node_id_t block;

    /* Index in `block`'s kids of the statement being resolved. */
    uint32_t cur;

    /* Scope id, as stored in local_slot_t.scope. */
    uint32_t id;

    /* True for the file scope, whose bindings are globals. */
    bool file;

    /*
     * Name -> later_name_t, for every binding of `block`'s statements:
     * built by declared_later() the first time a lookup fails in this
     * scope (`indexed` tells), so a block with many failed lookups is
     * still scanned once.
     */
    map_t later;
    bool indexed;
} scope_t;

/*
 * One binding item of a block, as declared_later() indexes it: the item,
 * its statement and that statement's index in the block, and the next item
 * of the block that binds the same name.
 */
typedef struct later_bind_t {
    struct later_bind_t *next;
    node_id_t item;
    node_id_t stmt;
    uint32_t index;
} later_bind_t;

/*
 * The bindings of one name in a block, in statement order, and `at`, the
 * first of them at or after statement `from`, where the last search began.
 */
typedef struct later_name_t {
    later_bind_t *first;
    later_bind_t *at;
    uint32_t from;
} later_name_t;

/* Per-function state of the walk. */
typedef struct fn_ctx_t {
    /* The AST_FUNCTION being resolved, or 0 for <main>. */
    node_id_t fn;

    /* Slots handed out so far in this function's frame. */
    uint32_t nslots;

    /* Loops around the current statement, within this function. */
    uint32_t loops;

    /* The innermost of them, the one a `<` leaves, or NODE_NONE. */
    node_id_t loop;

    /* The first bare `^` of the function, or NODE_NONE. */
    node_id_t bare_return;

    /* True once the function has a `^ value`. */
    bool value_return;

    /* True once the function has a `^ value` in unreachable code. */
    bool dead_value_return;

    /* True once the function has a `!` error return. */
    bool error_return;

    /*
     * True when the walk stopped at the depth limit somewhere in the body's
     * code that can run (see enter()).
     */
    bool cut;

    /* Owning shape while resolving a method body; SHAPE_NONE otherwise. */
    shape_id_t shape;
} fn_ctx_t;

/* Walk state. */
typedef struct resolver_t {
    /* Arena for every table, scope, and message. */
    arena_t *arena;

    /* The tree being resolved. */
    const ast_t *ast;

    /* Where diagnostics go, or NULL. */
    diag_array_t *diags;

    /* The result being filled in. */
    resolve_t *out;

    /* Innermost scope. */
    scope_t *scope;

    /* Innermost function. */
    fn_ctx_t *fn;

    /*
     * Per node, for a bind item: PREDECLARED when predeclare_functions()
     * declared it, then BOUND once the walk reaches its statement.
     */
    uint8_t *predeclared;

    /* Scratch stack for subtree_range(). */
    array_t(node_id_t) stack;

    /* Current recursion depth. */
    uint32_t depth;

    /* True once "nesting too deep to check" has been reported. */
    bool depth_reported;

    /*
     * Above 0 while the walk is in code that can never run (see
     * "Reachability" in types/scope.h): it is resolved, but REPORT is
     * silent and the function's returns are not counted. The body of a
     * function literal starts again at 0.
     */
    uint32_t dead;

    /* Per node, the REACH_* facts resolve_stmts() found. */
    uint8_t *reach;
} resolver_t;

/* Bits in `resolver_t.reach`. */
enum : uint8_t {
    /* Block (or the file): resolve_stmts() walked its statements. */
    REACH_WALKED = 1u << 0,

    /* Block (or the file): control can reach its end. */
    REACH_COMPLETES = 1u << 1,

    /* Loop: a `<` that can run leaves it. */
    REACH_BREAKS = 1u << 2,
};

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
static const char *unsupported_target(const ast_t *ast, node_id_t id) {
    const ast_node_t *node = ast_get(ast, id);
    if (node == nullptr) {
        return nullptr;
    }
    switch (node->kind) {
    case AST_INDEX:
        return "indexing is not supported yet in check v0";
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
    case AST_LIST:
        return "lists are not supported yet in check v0";
    case AST_OBJECT:
    case AST_OBJ_FIELD:
        return "objects are not supported yet in check v0";
    case AST_INDEX:
    case AST_PATH:
        return unsupported_target(ast, id);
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
    case AST_IMPORT:
        return "import is not supported yet in check v0";
    case AST_EXPORT:
        return "export is not supported yet in check v0";
    case AST_ERR_RETURN:
        return "'!' error returns are not supported yet in check v0";
    case AST_ARM_DOLLAR:
    case AST_ARM_BANG:
    case AST_ARM_PERCENT:
        return "typed match arms ('$', '!', '%') are not supported yet in check v0";
    case AST_LOOP:
        return node->a != NODE_NONE ? "for-in loops are not supported yet in check v0" : nullptr;
    case AST_BINARY:
        return node->op == TOK_DOT_DOT ? "'..' ranges are not supported yet in check v0" : nullptr;
    case AST_CALL: {
        const ast_node_t *callee = ast_get(ast, node->a);
        if (callee == nullptr || callee->kind == AST_IDENT || callee->kind == AST_ERROR ||
            callee->kind == AST_FIELD) {
            return nullptr;
        }
        if (callee->kind == AST_RECEIVER && callee->a != NODE_NONE) {
            return nullptr;
        }
        const char *target = unsupported_target(ast, node->a);
        return target != nullptr
                   ? target
                   : "calls through an expression are not supported yet in check v0 "
                     "(only direct calls to a named function)";
    }
    case AST_ASSIGN: {
        const ast_node_t *target = ast_get(ast, node->a);
        if (target == nullptr || target->kind == AST_IDENT || target->kind == AST_ERROR ||
            target->kind == AST_FIELD || target->kind == AST_RECEIVER) {
            return nullptr;
        }
        const char *message = unsupported_target(ast, node->a);
        return message != nullptr ? message
                                  : "assignment to this target is not supported yet in check v0";
    }
    default:
        return nullptr;
    }
}

/* Marks the result unusable after an allocation failure. */
static void set_oom(resolver_t *r) {
    r->out->oom = true;
}

/*
 * Reports at node `id`, unless the walk is in unreachable code, which
 * reports nothing beyond "unreachable code". A failed allocation sets
 * `oom`.
 */
#define REPORT(r, id, ...)                                                       \
    do {                                                                         \
        if ((r)->dead == 0) {                                                    \
            (r)->out->has_errors = true;                                         \
            if (!types_report((r)->arena, (r)->diags, (r)->ast, (id),            \
                              __VA_ARGS__)) {                                    \
                set_oom(r);                                                      \
            }                                                                    \
        }                                                                        \
    } while (0)

/*
 * Enters one level of recursion at node `id`. Returns false, reporting the
 * first time, when RESOLVE_MAX_DEPTH is reached; the node is then flagged
 * RESOLVE_F_TOO_DEEP for the checker and must not be entered. Pair a true
 * return with leave().
 */
static bool enter(resolver_t *r, node_id_t id) {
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

static void leave(resolver_t *r) {
    r->depth--;
}

/* Pushes a scope over `block` in the current function. NULL on OOM. */
static scope_t *push_scope(resolver_t *r, node_id_t block, bool file) {
    scope_t *scope = arena_new(r->arena, scope_t);
    if (scope == nullptr) {
        set_oom(r);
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

static void pop_scope(resolver_t *r, scope_t *scope) {
    r->scope = scope->parent;
}

/* The name of identifier node `id`, or an empty slice for any other node. */
static str_t ident_name(const ast_t *ast, node_id_t id) {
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

/* Outcome of lookup(). */
typedef enum : uint8_t {
    LOOKUP_FOUND,   /* in the current function's namespace */
    LOOKUP_OUTER,   /* bound outside it, and usable: a function or a constant */
    LOOKUP_CAPTURE, /* bound outside it, and not usable: a capture */
    LOOKUP_MISSING, /* not visible */
} lookup_t;

/*
 * Finds `name` in the scope chain; stores the symbol in `*out` unless
 * missing. Of the names bound outside the current function, a pre-declared
 * function (`$ g = (...) { ... }`) and a `#` constant are usable: their
 * values are known statically, so nothing has to be carried into the inner
 * function. Every other outer name is a capture; see "Walk".
 */
static lookup_t lookup(const resolver_t *r, str_t name, symbol_id_t *out) {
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
            return sym->fn_value != NODE_NONE || sym->kind == BIND_HASH ? LOOKUP_OUTER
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
    str_t name = ident_name(r->ast, name_node);
    symbol_id_t old = SYMBOL_NONE;
    lookup_t found = lookup(r, name, &old);
    if (r->scope->file && str_eq_cstr(name, "print")) {
        REPORT(r, name_node, "'print' is a builtin");
    } else if (r->scope->file && map_has(&r->out->shape_map, name)) {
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
        set_oom(r);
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
        .global = r->scope->file,
    };
    if (!array_push(r->arena, &r->out->symbols, symbol) ||
        !map_put(&r->scope->names, name, (void *)(uintptr_t)id)) {
        set_oom(r);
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
                             ? ident_name(r->ast, item->a)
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
            set_oom(r);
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
        /* The rules of lookup(), for a binding not declared yet. */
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
static void report_capture(resolver_t *r, node_id_t at, str_t name, bool assign) {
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

/* Reports a name that lookup() did not find, at `at`: a read, or a write when `assign`. */
static void report_missing(resolver_t *r, node_id_t at, str_t name, bool assign) {
    switch (declared_later(r, name)) {
    case LATER_USABLE:
        REPORT(r, at, "'%.*s' is used before its definition", STR_ARG(name));
        break;
    case LATER_CAPTURE:
        report_capture(r, at, name, assign);
        break;
    case LATER_NONE:
        REPORT(r, at, "undefined name '%.*s'", STR_ARG(name));
        break;
    }
}

/* Resolves the identifier use `id`. */
static void resolve_use(resolver_t *r, node_id_t id) {
    str_t name = ident_name(r->ast, id);
    symbol_id_t symbol = SYMBOL_NONE;
    switch (lookup(r, name, &symbol)) {
    case LOOKUP_FOUND:
    case LOOKUP_OUTER:
        r->out->symbol_of[id] = symbol;
        break;
    case LOOKUP_CAPTURE:
        report_capture(r, id, name, false);
        break;
    case LOOKUP_MISSING:
        if (str_eq_cstr(name, "print")) {
            REPORT(r, id, "'print' is a builtin, not a value");
        } else {
            report_missing(r, id, name, false);
        }
        break;
    }
}

/*
 * Records that `record` (a `~` bind item or an AST_ASSIGN target ident)
 * assigns `symbol`, or reports at `at` that the symbol cannot be assigned.
 */
static void resolve_assign_to(resolver_t *r, node_id_t at, node_id_t record, symbol_id_t symbol) {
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

static void resolve_expr(resolver_t *r, node_id_t id);
static void resolve_stmts(resolver_t *r, node_id_t block);
static void predeclare_functions(resolver_t *r, node_id_t block);
static void *alloc_filled(arena_t *arena, size_t count, size_t size, int fill);
static const char *fn_label(resolver_t *r, const fn_info_t *info);

/*
 * Stores in `*lo` / `*hi` the smallest and largest node id in the subtree
 * of `root`, walking a, b, c, and kids with an explicit stack so a deep
 * chain cannot overflow the C stack.
 */
static void subtree_range(resolver_t *r, node_id_t root, node_id_t *lo, node_id_t *hi) {
    *lo = root;
    *hi = root;
    r->stack.len = 0;
    if (!array_push(r->arena, &r->stack, root)) {
        set_oom(r);
        return;
    }
    while (r->stack.len > 0) {
        node_id_t id = array_pop(&r->stack);
        const ast_node_t *node = ast_get(r->ast, id);
        if (node == nullptr) {
            continue;
        }
        *lo = id < *lo ? id : *lo;
        *hi = id > *hi ? id : *hi;
        node_id_t slots[3] = {node->a, node->b, node->c};
        for (int i = 0; i < 3; i++) {
            if (slots[i] != NODE_NONE && !array_push(r->arena, &r->stack, slots[i])) {
                set_oom(r);
                return;
            }
        }
        node_list_t kids = ast_kids(r->ast, id);
        for (uint32_t i = 0; i < kids.len; i++) {
            if (!array_push(r->arena, &r->stack, kids.items[i])) {
                set_oom(r);
                return;
            }
        }
    }
}

/* The block of match arm `arm`, or NODE_NONE. */
static node_id_t arm_block(const ast_node_t *arm) {
    switch (arm->kind) {
    case AST_ARM_DOLLAR:
    case AST_ARM_BANG:
    case AST_ARM_PERCENT:
        return arm->b;
    default:
        return arm->a;
    }
}

/*
 * True when control can reach the end of `block`, a block or the file,
 * as resolve_stmts() found. One the walk did not enter (past the depth
 * limit, or not a block) counts as able to: nothing is reported
 * unreachable on a guess.
 */
static bool walked_completes(const resolver_t *r, node_id_t block) {
    if (block == NODE_NONE || block >= r->ast->nodes.len) {
        return true;
    }
    uint8_t reach = r->reach[block];
    return (reach & REACH_WALKED) == 0 || (reach & REACH_COMPLETES) != 0;
}

/* True when match `id` is exhaustive: a `:` arm, or both `|` and `_` arms. */
static bool match_exhaustive(const ast_t *ast, node_id_t id) {
    node_list_t arms = ast_kids(ast, id);
    bool has_true = false;
    bool has_false = false;
    for (uint32_t i = 0; i < arms.len; i++) {
        const ast_node_t *arm = ast_get(ast, arms.items[i]);
        if (arm == nullptr) {
            continue;
        }
        if (arm->kind == AST_ARM_COLON) {
            return true;
        }
        has_true = has_true || arm->kind == AST_ARM_PIPE;
        has_false = has_false || arm->kind == AST_ARM_FALSE;
    }
    return has_true && has_false;
}

/*
 * True when match `id`, already resolved, can complete: it is not
 * exhaustive, or one of its arms can reach its end. A typed arm, which the
 * walk rejects without entering, counts as one that can.
 */
static bool match_completes(const resolver_t *r, node_id_t id) {
    if (!match_exhaustive(r->ast, id)) {
        return true;
    }
    node_list_t arms = ast_kids(r->ast, id);
    for (uint32_t i = 0; i < arms.len; i++) {
        const ast_node_t *arm = ast_get(r->ast, arms.items[i]);
        if (arm == nullptr) {
            return true;
        }
        if ((r->out->flags[arms.items[i]] & RESOLVE_F_UNREACHABLE) != 0) {
            continue;
        }
        if (walked_completes(r, arm_block(arm))) {
            return true;
        }
        if (arm->kind == AST_ARM_COLON) {
            break;
        }
    }
    return false;
}

/*
 * True when loop `id`, already resolved, can complete: it has a condition
 * (a `* cond` or a for-in loop may stop), or a `<` that can run leaves it.
 * A loop whose body the walk did not enter counts as one that can.
 */
static bool loop_completes(const resolver_t *r, const ast_node_t *node, node_id_t id) {
    if (node->a != NODE_NONE || node->b != NODE_NONE) {
        return true;
    }
    if (node->c == NODE_NONE || node->c >= r->ast->nodes.len ||
        (r->reach[node->c] & REACH_WALKED) == 0) {
        return true;
    }
    return (r->reach[id] & REACH_BREAKS) != 0;
}

/* The 1-based line of node `id`'s first token, or 0. */
static uint32_t node_line(const ast_t *ast, node_id_t id) {
    const ast_node_t *node = ast_get(ast, id);
    const token_t *tok = node != nullptr ? ast_token(ast, node->first_token) : nullptr;
    return tok != nullptr ? tok->line : 0;
}

/*
 * Reports statement `at` as unreachable: `stop`, earlier in the block,
 * cannot complete.
 */
static void report_unreachable(resolver_t *r, node_id_t at, node_id_t stop) {
    const ast_node_t *node = ast_get(r->ast, stop);
    uint32_t line = node_line(r->ast, stop);
    if (node == nullptr) {
        return;
    }
    switch (node->kind) {
    case AST_RETURN:
        REPORT(r, at, "unreachable code: nothing after the '^' on line %" PRIu32 " can run", line);
        break;
    case AST_ERR_RETURN:
        REPORT(r, at, "unreachable code: nothing after the '!' on line %" PRIu32 " can run", line);
        break;
    case AST_BREAK:
        REPORT(r, at, "unreachable code: nothing after the '<' on line %" PRIu32 " can run", line);
        break;
    case AST_CONTINUE:
        REPORT(r, at, "unreachable code: nothing after the '>' on line %" PRIu32 " can run", line);
        break;
    case AST_IF:
        REPORT(r, at,
               "unreachable code: nothing after the '?' on line %" PRIu32
               " can run, since none of its branches can reach its end",
               line);
        break;
    case AST_MATCH:
        REPORT(r, at,
               "unreachable code: nothing after the '|' on line %" PRIu32
               " can run, since none of its arms can reach its end",
               line);
        break;
    case AST_LOOP:
        REPORT(r, at,
               "unreachable code: nothing after the '*' on line %" PRIu32
               " can run, since the loop never ends",
               line);
        break;
    default:
        break;
    }
}

/*
 * Reports an option-shaped function: it has a `^ value` and also a bare
 * `^` or an end that control can reach (`falls_off`), each of which
 * returns "none". Returns true when the function is option-shaped.
 */
static bool report_option_shape(resolver_t *r, const fn_ctx_t *ctx, uint32_t index,
                                bool falls_off) {
    if (!ctx->value_return) {
        return false;
    }
    bool bare = ctx->bare_return != NODE_NONE;
    bool off = !bare && falls_off && !ctx->error_return && !ctx->cut;
    if (!bare && !off) {
        return false;
    }
    uint32_t here_dead = r->dead;
    r->dead = 0;
    const fn_info_t *info = &r->out->fns.items[index];
    if (bare) {
        REPORT(r, ctx->bare_return,
               "'^' without a value in a %s that returns values: option-shaped functions "
               "are not supported yet in check v0",
               index == 0 ? "script" : "function");
    } else {
        const char *who = index == 0 ? "the script" : fn_label(r, info);
        REPORT(r, info->node,
               "%s returns values but can also reach its end, which returns none: "
               "option-shaped functions are not supported yet in check v0",
               who);
    }
    r->dead = here_dead;
    return true;
}

/* True when the function's return type cannot be determined or is unsupported. */
static bool fn_return_unsupported(const fn_ctx_t *ctx, bool falls_off, bool option) {
    return ctx->error_return || ctx->cut || option ||
           (ctx->dead_value_return && !ctx->value_return && ctx->bare_return == NODE_NONE &&
            !falls_off);
}

/*
 * Resolves the function literal `id` as a function of its own, bound to
 * `name` (empty when it is not a binding's initializer). When `method_shape`
 * is not SHAPE_NONE, reserves slot 0 for the implicit receiver `.` and
 * enables receiver expressions inside the method body.
 */
static void resolve_function_or_method(resolver_t *r, node_id_t id, str_t name,
                                       shape_id_t method_shape) {
    const ast_node_t *node = ast_get(r->ast, id);
    if (!enter(r, id)) {
        return;
    }
    bool is_method = method_shape != SHAPE_NONE;
    str_t full_name = name;
    if (is_method && (size_t)method_shape < r->out->shapes.len) {
        str_t sname = r->out->shapes.items[method_shape].name;
        size_t len = sname.len + 1 + name.len;
        char *buf = arena_alloc(r->arena, len + 1);
        if (buf == nullptr) {
            set_oom(r);
            leave(r);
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
    subtree_range(r, id, &info.lo, &info.hi);
    uint32_t index = (uint32_t)r->out->fns.len;
    if (r->out->oom || !array_push(r->arena, &r->out->fns, info)) {
        set_oom(r);
        leave(r);
        return;
    }
    r->out->fn_index[id] = index;

    fn_ctx_t ctx = {.fn = id, .loop = NODE_NONE, .bare_return = NODE_NONE, .shape = method_shape};
    fn_ctx_t *outer_fn = r->fn;
    r->fn = &ctx;
    /* A function bound in unreachable code can still be called. */
    uint32_t outer_dead = r->dead;
    r->dead = 0;
    scope_t *scope = push_scope(r, node->a, false);
    uint32_t nparams = 0;
    symbol_id_t recv_sym = SYMBOL_NONE;
    if (scope != nullptr) {
        if (is_method) {
            if (r->out->symbols.len >= (size_t)SYMBOL_NONE) {
                set_oom(r);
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
                    set_oom(r);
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
            resolve_stmts(r, node->a);
        } else {
            ctx.cut = true;
        }
        pop_scope(r, scope);
    }
    r->fn = outer_fn;
    r->dead = outer_dead;

    /*
     * A bare `^`, or reaching the end, is "none" in a function that also
     * returns values, which makes it option-shaped, as a `!` makes it
     * result-shaped. A plain method with no `^` at all falls off and returns
     * its receiver `.`, which report_option_shape() leaves alone.
     */
    bool falls_off = walked_completes(r, node->a);
    bool option = report_option_shape(r, &ctx, index, falls_off);
    fn_info_t *done = &r->out->fns.items[index];
    done->nslots = ctx.nslots;
    done->nparams = nparams;
    done->recv_sym = recv_sym;
    done->falls_off = falls_off;
    done->return_unsupported = fn_return_unsupported(&ctx, falls_off, option);
    leave(r);
}

static void resolve_function(resolver_t *r, node_id_t id, str_t name) {
    resolve_function_or_method(r, id, name, SHAPE_NONE);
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

static void resolve_named_struct(resolver_t *r, node_id_t id, const ast_node_t *node) {
    node_list_t segments = ast_kids(r->ast, node->a);
    if (segments.len != 1) {
        REPORT(r, node->a, "multi-segment paths are not supported yet in check v0");
        return;
    }
    str_t sname = ident_name(r->ast, segments.items[0]);
    shape_id_t sid = resolve_find_shape(r->out, sname);
    if (sid == SHAPE_NONE) {
        REPORT(r, segments.items[0], "unknown shape '%.*s'", STR_ARG(sname));
        const ast_node_t *obj = ast_get(r->ast, node->b);
        if (obj != nullptr && obj->kind == AST_OBJECT) {
            node_list_t fields = ast_kids(r->ast, node->b);
            for (uint32_t i = 0; i < fields.len; i++) {
                const ast_node_t *f = ast_get(r->ast, fields.items[i]);
                if (f != nullptr && f->kind == AST_OBJ_FIELD) {
                    resolve_expr(r, f->b);
                }
            }
        }
        return;
    }
    r->out->shape_of[id] = sid;
    const shape_info_t *shape = &r->out->shapes.items[sid];
    bool *seen = shape->nfields > 0 ? alloc_filled(r->arena, shape->nfields, 1, 0) : nullptr;
    if (shape->nfields > 0 && seen == nullptr) {
        set_oom(r);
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
            resolve_expr(r, f->b);
            str_t key = ident_name(r->ast, f->a);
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

static void resolve_expr(resolver_t *r, node_id_t id) {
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
        resolve_function(r, id, (str_t){0});
        return;
    }
    if (!enter(r, id)) {
        return;
    }
    switch (node->kind) {
    case AST_IDENT:
        resolve_use(r, id);
        break;
    case AST_NUMBER:
    case AST_TAGGED:
        resolve_literal(r, id, false);
        break;
    case AST_STRING: {
        string_status_t st = type_decode_string(r->arena, r->ast, id, nullptr);
        if (st == STRING_INTERPOLATION) {
            r->out->flags[id] |= RESOLVE_F_REJECTED;
            REPORT(r, id, "string interpolation is not supported yet");
        }
        break;
    }
    case AST_CAST:
        if ((node->flags & AST_F_KNOWN_WIDTH) == 0) {
            str_t tag = ast_node_text(r->ast, node->a);
            REPORT(r, id, "unknown width tag '%.*s'", STR_ARG(tag));
        }
        resolve_expr(r, node->b);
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
            resolve_expr(r, node->a);
        }
        break;
    }
    case AST_GROUP:
        resolve_expr(r, node->a);
        break;
    case AST_BINARY:
        resolve_expr(r, node->a);
        resolve_expr(r, node->b);
        break;
    case AST_FIELD:
        resolve_expr(r, node->a);
        break;
    case AST_RECEIVER:
        if (r->fn->shape == SHAPE_NONE) {
            REPORT(r, id, "'.' can only be used inside a method");
        } else {
            r->out->shape_of[id] = r->fn->shape;
        }
        break;
    case AST_NAMED_STRUCT:
        resolve_named_struct(r, id, node);
        break;
    case AST_CALL: {
        const ast_node_t *callee = ast_get(r->ast, node->a);
        node_list_t args = ast_kids(r->ast, id);
        if (callee != nullptr && callee->kind == AST_IDENT &&
            str_eq_cstr(ident_name(r->ast, node->a), "print")) {
            symbol_id_t sym = SYMBOL_NONE;
            if (lookup(r, ident_name(r->ast, node->a), &sym) == LOOKUP_MISSING) {
                r->out->flags[id] |= RESOLVE_F_BUILTIN_PRINT;
                if (args.len != 1) {
                    REPORT(r, id, "'print' takes 1 argument, but %" PRIu32 " %s given",
                           args.len, args.len == 1 ? "was" : "were");
                }
                for (uint32_t i = 0; i < args.len; i++) {
                    resolve_expr(r, args.items[i]);
                }
                break;
            }
        }
        resolve_expr(r, node->a);
        for (uint32_t i = 0; i < args.len; i++) {
            resolve_expr(r, args.items[i]);
        }
        break;
    }
    default:
        if (node->kind == AST_ERROR) {
            r->out->has_errors = true;
        }
        break;
    }
    leave(r);
}

/* True when `name` is SCREAMING_SNAKE_CASE: A-Z first, then A-Z, 0-9, or `_`. */
static bool screaming_snake(str_t name) {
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
 * rejected as well (and reads like it), but check_constant() reports only
 * the first.
 */
static node_id_t non_constant(const resolver_t *r, node_id_t id) {
    const ast_node_t *node = ast_get(r->ast, id);
    if (node == nullptr || (r->out->flags[id] & RESOLVE_F_TOO_DEEP) != 0 ||
        resolve_unsupported(r->ast, id) != nullptr) {
        return NODE_NONE;
    }
    switch (node->kind) {
    case AST_NUMBER:
    case AST_TAGGED:
    case AST_STRING:
    case AST_TRUE:
    case AST_FALSE:
    case AST_FUNCTION:
    case AST_ERROR:
        return NODE_NONE;
    case AST_GROUP:
    case AST_UNARY:
        return non_constant(r, node->a);
    case AST_CAST:
        return non_constant(r, node->b);
    case AST_BINARY: {
        node_id_t left = non_constant(r, node->a);
        return left != NODE_NONE ? left : non_constant(r, node->b);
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
static void check_constant(resolver_t *r, node_id_t item) {
    const ast_node_t *node = ast_get(r->ast, item);
    node_id_t name_node = node->a;
    node_id_t init = node->b;
    str_t name = ident_name(r->ast, name_node);
    if (!screaming_snake(name)) {
        REPORT(r, name_node, "'#' constant name '%.*s' must be SCREAMING_SNAKE_CASE",
               STR_ARG(name));
    }
    node_id_t bad = non_constant(r, init);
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
        str_t other = ident_name(r->ast, bad);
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
        resolve_expr(r, item->b);
        return;
    }
    str_t name = ident_name(r->ast, item->a);

    if ((r->predeclared[id] & ~PREDECLARED_SHADOW) == PREDECLARED) {
        if ((r->predeclared[id] & PREDECLARED_SHADOW) != 0) {
            REPORT(r, item->a,
                   "'%.*s' is already declared outside this function (names cannot be shadowed)",
                   STR_ARG(name));
        }
        r->predeclared[id] = BOUND;
    }
    symbol_id_t target = SYMBOL_NONE;
    lookup_t found = stmt_kind == AST_TILDE_BIND ? lookup(r, name, &target) : LOOKUP_MISSING;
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
        resolve_expr(r, item->b);
        /* Keep RESOLVE_F_ASSIGN even on rejection so check_bind_item() does
         * not fall through into new-binding checks and emit cascades. */
        r->out->flags[id] |= RESOLVE_F_ASSIGN;
        resolve_assign_to(r, item->a, id, target);
        return;
    }
    if (found == LOOKUP_CAPTURE) {
        /*
         * `~` on a `$` or `~` bound outside the function would assign it,
         * which closed functions cannot do. The name is still declared as a
         * local below, so its later uses here do not report again.
         */
        report_capture(r, item->a, name, true);
    }

    if (init == nullptr) {
        REPORT(r, id, "binding requires an initializer");
    } else if (init->kind == AST_FUNCTION) {
        resolve_function(r, item->b, name);
    } else {
        resolve_expr(r, item->b);
    }
    if (stmt_kind == AST_HASH_BIND && init != nullptr) {
        check_constant(r, id);
    } else if (stmt_kind == AST_HASH_BIND && !screaming_snake(name)) {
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
    scope_t *scope = push_scope(r, id, false);
    if (scope == nullptr) {
        return;
    }
    resolve_stmts(r, id);
    pop_scope(r, scope);
}

/*
 * Collects all top-level `%` shape declarations and `@` extension blocks
 * before file-scope statements are walked, so shapes and their members are
 * visible in any order.
 */
static void collect_shapes(resolver_t *r, node_id_t file_block) {
    node_list_t stmts = ast_kids(r->ast, file_block);

    /* Pass 1: primary `% name { ... }` declarations. */
    for (uint32_t i = 0; i < stmts.len && !r->out->oom; i++) {
        node_id_t sid_node = stmts.items[i];
        const ast_node_t *stmt = ast_get(r->ast, sid_node);
        if (stmt == nullptr || stmt->kind != AST_PERCENT_SHAPE) {
            continue;
        }
        str_t name = ident_name(r->ast, stmt->a);
        if (name.ptr == nullptr) {
            continue;
        }
        if (map_has(&r->out->shape_map, name)) {
            REPORT(r, stmt->a, "shape '%.*s' is already declared", STR_ARG(name));
            continue;
        }
        if (r->out->shapes.len >= (size_t)SHAPE_NONE) {
            set_oom(r);
            return;
        }
        shape_id_t sid = (shape_id_t)r->out->shapes.len;
        shape_info_t info = {.name = name, .decl = sid_node};
        map_init(&info.member_map, r->arena);
        if (!array_push(r->arena, &r->out->shapes, info) ||
            !map_put(&r->out->shape_map, name, (void *)(uintptr_t)sid)) {
            set_oom(r);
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
        str_t name = ident_name(r->ast, stmt->a);
        if (name.ptr == nullptr) {
            continue;
        }
        shape_id_t sid = resolve_find_shape(r->out, name);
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
                str_t mname = ident_name(r->ast, item->a);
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
                if (bkind == BIND_HASH && !screaming_snake(mname)) {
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
                    set_oom(r);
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
            set_oom(r);
            return;
        }
        for (size_t i = 0; i < r->out->shapes.len; i++) {
            r->out->shape_names[i] = r->out->shapes.items[i].name;
        }
    }
}

/* Resolves field defaults and method bodies inside a `%` or `@` shape block. */
static void resolve_shape_block(resolver_t *r, node_id_t stmt_id, const ast_node_t *stmt) {
    if (!r->scope->file) {
        REPORT(r, stmt_id, "shapes can only be declared at the file scope");
        return;
    }
    shape_id_t sid = r->out->shape_of[stmt_id];
    if (sid == SHAPE_NONE) {
        return;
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
            resolve_function_or_method(r, mem->fn_node, mem->name, sid);
        } else if (mem->default_expr != NODE_NONE) {
            resolve_expr(r, mem->default_expr);
            node_id_t bad = non_constant(r, mem->default_expr);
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

/* Resolves an assignment to a field chain (`~ x.f = v`, `~ .f = v`, etc.). */
static void resolve_field_assign(resolver_t *r, const ast_node_t *node) {
    resolve_expr(r, node->b);
    node_id_t root_id = node->a;
    const ast_node_t *root = ast_get(r->ast, root_id);
    while (root != nullptr && root->kind == AST_FIELD) {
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
        str_t name = ident_name(r->ast, root_id);
        symbol_id_t symbol = SYMBOL_NONE;
        switch (lookup(r, name, &symbol)) {
        case LOOKUP_FOUND: {
            const symbol_t *sym = &r->out->symbols.items[symbol];
            r->out->symbol_of[root_id] = symbol;
            if (sym->kind != BIND_TILDE && sym->kind != BIND_PARAM) {
                const char *why = sym->kind == BIND_HASH ? "it is a constant bound with '#'"
                                                         : "it is immutable, bound with '$'";
                REPORT(r, root_id, "cannot assign to field of '%.*s': %s", STR_ARG(sym->name),
                       why);
            }
            break;
        }
        case LOOKUP_OUTER: {
            const symbol_t *sym = &r->out->symbols.items[symbol];
            const char *why = sym->kind == BIND_HASH ? "it is a constant bound with '#'"
                                                     : "it is immutable, bound with '$'";
            REPORT(r, root_id, "cannot assign to field of '%.*s': %s", STR_ARG(sym->name), why);
            break;
        }
        case LOOKUP_CAPTURE:
            report_capture(r, root_id, name, true);
            break;
        case LOOKUP_MISSING:
            report_missing(r, root_id, name, true);
            break;
        }
        return;
    }
    /* Temporary receiver (call result, literal, parenthesized expr, etc.). */
    resolve_expr(r, root_id);
    REPORT(r, node->a, "cannot assign to a field of a temporary value");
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
    if (!enter(r, id)) {
        return;
    }
    switch (node->kind) {
    case AST_PERCENT_SHAPE:
    case AST_AT_SHAPE:
        resolve_shape_block(r, id, node);
        break;
    case AST_RETURN:
        /*
         * `^ value` returns; a bare `^` (a == NODE_NONE) returns unit, or
         * "none" in a function that also has a `^ value` (see
         * report_option_shape()).
         */
        if (!live) {
            /* Unreachable: not one of the function's returns. */
            r->fn->dead_value_return = r->fn->dead_value_return || node->a != NODE_NONE;
        } else if (node->a == NODE_NONE) {
            r->fn->bare_return = r->fn->bare_return == NODE_NONE ? id : r->fn->bare_return;
        } else {
            r->fn->value_return = true;
        }
        resolve_expr(r, node->a);
        break;
    case AST_EXPR_STMT:
        resolve_expr(r, node->a);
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
        if (target != nullptr && (target->kind == AST_FIELD || target->kind == AST_RECEIVER)) {
            resolve_field_assign(r, node);
            break;
        }
        resolve_expr(r, node->b);
        if (target != nullptr && target->kind == AST_IDENT) {
            str_t name = ident_name(r->ast, node->a);
            symbol_id_t symbol = SYMBOL_NONE;
            switch (lookup(r, name, &symbol)) {
            case LOOKUP_FOUND:
                resolve_assign_to(r, node->a, node->a, symbol);
                break;
            case LOOKUP_OUTER:
                /* An outer function or constant: `$` or `#`, so this reports. */
                resolve_assign_to(r, node->a, node->a, symbol);
                break;
            case LOOKUP_CAPTURE:
                report_capture(r, node->a, name, true);
                break;
            case LOOKUP_MISSING:
                report_missing(r, node->a, name, true);
                break;
            }
        }
        break;
    }
    case AST_IF:
    case AST_ELSE:
        resolve_expr(r, node->a);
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
        resolve_expr(r, node->b);
        node_id_t outer_loop = r->fn->loop;
        r->fn->loops++;
        r->fn->loop = id;
        resolve_block(r, node->c);
        r->fn->loop = outer_loop;
        r->fn->loops--;
        break;
    }
    case AST_MATCH: {
        resolve_expr(r, node->a);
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
                           node_line(r->ast, arms.items[default_arm]));
                }
                r->out->flags[arms.items[i]] |= RESOLVE_F_UNREACHABLE;
                r->dead++;
                const char *arm_unsupported = resolve_unsupported(r->ast, arms.items[i]);
                if (arm_unsupported == nullptr) {
                    if (arm->kind == AST_ARM_COND) {
                        node_list_t conds = ast_kids(r->ast, arms.items[i]);
                        for (uint32_t j = 0; j < conds.len; j++) {
                            resolve_expr(r, conds.items[j]);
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
                    resolve_expr(r, conds.items[j]);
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
    leave(r);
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
static void resolve_stmts(resolver_t *r, node_id_t block) {
    predeclare_functions(r, block);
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
            report_unreachable(r, id, stop);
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
            chain_completes = chain_completes || walked_completes(r, stmt->b);
            const ast_node_t *next = i + 1 < stmts.len ? ast_get(r->ast, stmts.items[i + 1]) : nullptr;
            bool continues = next != nullptr && next->kind == AST_ELSE && else_may_follow(stmt);
            if (!continues && chain != NODE_NONE && stmt->kind == AST_ELSE &&
                stmt->a == NODE_NONE && !chain_completes) {
                stop = chain;
            }
            break;
        }
        case AST_MATCH:
            if (!match_completes(r, id)) {
                stop = id;
            }
            break;
        case AST_LOOP:
            if (!loop_completes(r, stmt, id)) {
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
static void predeclare_functions(resolver_t *r, node_id_t block) {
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
                             ? ident_name(r->ast, item->a)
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
                set_oom(r);
            }
        }
    }
    r->scope->cur = 0;
}

/* A function's name for messages, `'f'`, or `this function`; in the arena, so it is never cut. */
static const char *fn_label(resolver_t *r, const fn_info_t *info) {
    if (info->name.len == 0) {
        return "this function";
    }
    char *label = arena_alloc(r->arena, info->name.len + 3);
    if (label == nullptr) {
        set_oom(r);
        return "this function";
    }
    label[0] = '\'';
    memcpy(label + 1, info->name.ptr, info->name.len);
    label[info->name.len + 1] = '\'';
    label[info->name.len + 2] = '\0';
    return label;
}

/* Allocates `count` elements of `size` bytes, each byte set to `fill`. */
static void *alloc_filled(arena_t *arena, size_t count, size_t size, int fill) {
    if (count == 0 || count > SIZE_MAX / size) {
        return nullptr;
    }
    void *items = arena_alloc(arena, count * size);
    if (items != nullptr) {
        memset(items, fill, count * size);
    }
    return items;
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
    out.symbol_of = alloc_filled(arena, n, sizeof *out.symbol_of, 0xFF);
    out.fn_index = alloc_filled(arena, n, sizeof *out.fn_index, 0xFF);
    out.shape_of = alloc_filled(arena, n, sizeof *out.shape_of, 0xFF);
    out.member_of = alloc_filled(arena, n, sizeof *out.member_of, 0xFF);
    out.scope_of = alloc_filled(arena, n, sizeof *out.scope_of, 0xFF);
    out.flags = alloc_filled(arena, n, sizeof *out.flags, 0);
    uint8_t *predeclared = alloc_filled(arena, n, 1, 0);
    uint8_t *reach = alloc_filled(arena, n, 1, 0);
    if (out.symbol_of == nullptr || out.fn_index == nullptr || out.shape_of == nullptr ||
        out.member_of == nullptr || out.scope_of == nullptr || out.flags == nullptr ||
        predeclared == nullptr || reach == nullptr) {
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
    scope_t *file = push_scope(&r, 0, true);
    if (file != nullptr) {
        collect_shapes(&r, 0);
        resolve_stmts(&r, 0);
        pop_scope(&r, file);
    }
    out.fns.items[0].nslots = main_fn.nslots;
    out.fns.items[0].falls_off = walked_completes(&r, 0);
    bool main_option = report_option_shape(&r, &main_fn, 0, out.fns.items[0].falls_off);
    out.fns.items[0].return_unsupported =
        fn_return_unsupported(&main_fn, out.fns.items[0].falls_off, main_option);
    return out;
}
