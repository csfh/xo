/*
 * types/check.c - The specializer, the type checker, the side tables, and
 * the text dump declared in types/check.h.
 *
 * Dump format
 * -----------
 * check_print() writes every instance in id order (`<main>` first, then in
 * the order they were first called). Each instance is a header line and
 * then one line per node it recorded, in node-id order:
 *
 *   instance <id> <name>(<arg type>, ...) -> <return type>
 *     #<node> <kind>: <type>[ -> instance <id>][ <role> sym <symbol> <name> slot <scope>:<index>]
 *     #<node> <kind>: <type>[ sym <symbol> <name>]
 *
 * <name> is `<main>`, the name the function literal was bound to, or
 * `<fn#<node>>` for an unnamed literal. <kind> is ast_kind_name(). <type> is
 * type_name(): `i64`, `ui8` (also for `byte`), `f64`, `bool`, `unit`,
 * `fn#<node>` for a function value, and `<error>` for something already
 * diagnosed. Which annotations follow the type:
 *
 *   call       ` -> instance <id>`: the instance it calls, when it was
 *              specialized (not when an argument is an error)
 *   bind_item  ` <role> sym <symbol> <name> slot <scope>:<index>`, where
 *              <role> is `$`, `~`, or `#` for a new binding and `assign`
 *              for a `~` item that assigns an existing one
 *   ident      ` param sym <symbol> <name> slot <scope>:<index>` for a
 *              parameter; ` sym <symbol> <name>` for a use of a binding
 *
 * Symbols, scopes, and slots are the resolve pass's (types/scope.h): the
 * same in every instance of a function. A node that names nothing (it was
 * diagnosed) has no annotation. Statements have no type and are not listed.
 * The dump is deterministic: it depends only on the source.
 */

#include "types/check.h"

#include <inttypes.h>
#include <string.h>

/*
 * Recursion depth at which the checker stops. It counts expressions,
 * statements, and nested specializations together, so it also bounds a
 * long chain of first calls (f calls g calls h ...). The resolve pass
 * already bounds the depth inside one function at a lower limit.
 */
constexpr uint32_t CHECK_MAX_DEPTH = 6000;

/* Most instances one check creates. See "Limits" in types/check.h. */
constexpr uint32_t CHECK_MAX_INSTANCES = 10000;

/* Walk state. */
typedef struct checker_t {
    /* The result being built. */
    check_t *c;

    /*
     * Diagnostics that belong to no single check of one instance: an
     * uninferable return type, and the depth and specialization limits.
     * They survive re-checks.
     */
    diag_array_t persist;

    /*
     * Per entry of `persist`: the instance it is about, whose call chain
     * its notes show, or INSTANCE_NONE.
     */
    instance_id_array_t persist_from;

    /* The instance whose body is being checked. */
    fn_instance_t *inst;

    /* `<main>`. */
    fn_instance_t *main;

    /* Scratch bytes for an instance key. */
    array_t(uint32_t) key;
    /*
     * The argument types of the calls being checked, innermost last: each
     * check_call() takes its slice on top and gives it back as it returns,
     * so this holds the deepest nest of calls, not every call of every
     * check; new_instance() copies what an instance keeps.
     */
    array_t(uint32_t) arg_types;

    /*
     * Per symbol: the type of a `#` constant once constant_type() computed
     * it, TYPE_UNKNOWN while it does, else TYPE_NONE. Allocated on first use.
     */
    type_id_t *const_types;

    /*
     * The instance constant_type() checks constant values in: it covers
     * every node, and its diagnostics are dropped. Not in check_t.instances.
     */
    fn_instance_t *scratch;

    /*
     * Per shape, per field_index: true when a literal or assignment passed an
     * untagged integer literal while the field's type was still TYPE_UNKNOWN.
     */
    bool **field_saw_literal;

    /* Set whenever a shape field type changes from TYPE_UNKNOWN during a pass. */
    bool field_progress;

    /* Current recursion depth. */
    uint32_t depth;

    /* True once the depth limit was reported. */
    bool depth_reported;

    /* True once CHECK_MAX_INSTANCES was reported. */
    bool limit_reported;
} checker_t;

/* Marks the result unusable after an allocation failure. */
static void set_oom(checker_t *k) {
    k->c->oom = true;
}

/* Reports into the current instance's diagnostics. */
#define REPORT(k, id, ...)                                                             \
    do {                                                                               \
        (k)->c->has_errors = true;                                                     \
        if (!types_report((k)->c->arena, &(k)->inst->diags, (k)->c->ast, (id),         \
                          __VA_ARGS__)) {                                              \
            set_oom(k);                                                                \
        }                                                                              \
    } while (0)

/*
 * Reports at `node` into the diagnostics that survive re-checks, about
 * instance `from` (NULL for none), whose call chain the notes show.
 */
#define REPORT_PERSIST(k, from, node, ...)                                             \
    do {                                                                               \
        const fn_instance_t *from_ = (from);                                           \
        instance_id_t from_id_ = from_ == nullptr ? INSTANCE_NONE : from_->id;         \
        (k)->c->has_errors = true;                                                     \
        if (!types_report((k)->c->arena, &(k)->persist, (k)->c->ast, (node), __VA_ARGS__) || \
            !array_push((k)->c->arena, &(k)->persist_from, from_id_)) {                \
            set_oom(k);                                                                \
        }                                                                              \
    } while (0)

/* A type name for a message; `buf` must hold 32 bytes. */
static const char *tname(const checker_t *k, type_id_t type, char buf[32]) {
    return type_name(&k->c->types, type, buf, 32);
}

/* The resolve record of `inst`'s function. */
static const fn_info_t *inst_info(const checker_t *k, const fn_instance_t *inst) {
    return &k->c->names.fns.items[inst->fn_info];
}

/* True when the instance is `<main>`. */
static bool is_main(const fn_instance_t *inst) {
    return inst->key.fn.node == 0;
}

/* Allocates `count` uint32_t entries, or returns NULL. `count` may be 0. */
static uint32_t *alloc_u32(arena_t *arena, size_t count) {
    if (count > SIZE_MAX / sizeof(uint32_t)) {
        return nullptr;
    }
    return arena_alloc(arena, count == 0 ? 1 : count * sizeof(uint32_t));
}

/* Fills `count` entries of `items` with `value`. */
static void fill_u32(uint32_t *items, size_t count, uint32_t value) {
    for (size_t i = 0; i < count; i++) {
        items[i] = value;
    }
}

/* Notes that the current check observed TYPE_UNKNOWN. */
static void saw_unknown(checker_t *k) {
    k->inst->saw_unknown = true;
}

/* Records `type` for `node` in the current instance, when the node is covered. */
static void set_type(checker_t *k, node_id_t node, type_id_t type) {
    fn_instance_t *inst = k->inst;
    if (node >= inst->lo && node - inst->lo < inst->count) {
        inst->types[node - inst->lo] = type;
    }
}

/*
 * Enters one level of recursion at `id`. Returns false, reporting once,
 * at CHECK_MAX_DEPTH. Pair a true return with leave().
 */
static bool enter(checker_t *k, node_id_t id) {
    if (k->depth >= CHECK_MAX_DEPTH) {
        if (!k->depth_reported) {
            REPORT_PERSIST(k, k->inst, id, "calls nest too deeply to check");
            k->depth_reported = true;
        }
        return false;
    }
    k->depth++;
    return true;
}

static void leave(checker_t *k) {
    k->depth--;
}

/*
 * A name for instance messages: `'fib'`, `the script`, or `this function`.
 * A name is copied into the arena, so a long one is never cut.
 */
static const char *fn_label(checker_t *k, const fn_instance_t *inst) {
    const fn_info_t *info = inst_info(k, inst);
    if (is_main(inst)) {
        return "the script";
    }
    if (info->name.len == 0) {
        return "this function";
    }
    char *label = arena_alloc(k->c->arena, info->name.len + 3);
    if (label == nullptr) {
        set_oom(k);
        return "this function";
    }
    label[0] = '\'';
    memcpy(label + 1, info->name.ptr, info->name.len);
    label[info->name.len + 1] = '\'';
    label[info->name.len + 2] = '\0';
    return label;
}

static type_id_t check_expr(checker_t *k, node_id_t id);
static bool ensure_scratch(checker_t *k);

/*
 * The type of the `#` constant `symbol`, whose bind item passed the
 * constant rules (RESOLVE_F_CONSTANT). Such a value is built only from
 * literals, other constants, and operators over them, so its type is the
 * same wherever it is read. It is computed once, on the first read, by
 * checking the value in the scratch instance, whose diagnostics are
 * dropped: the instance that runs the binding checks it again and reports
 * them. A read therefore never depends on how far the code around the
 * binding has been checked, and a function can read a constant whose
 * binding comes after the function's first call.
 */
static type_id_t constant_type(checker_t *k, symbol_id_t symbol) {
    check_t *c = k->c;
    if (!ensure_scratch(k)) {
        return TYPE_ERROR;
    }
    if (k->const_types == nullptr) {
        type_id_t *const_types = alloc_u32(c->arena, c->names.symbols.len);
        if (const_types == nullptr) {
            set_oom(k);
            return TYPE_ERROR;
        }
        fill_u32(const_types, c->names.symbols.len, TYPE_NONE);
        k->const_types = const_types;
    }
    type_id_t known = k->const_types[symbol];
    if (known == TYPE_UNKNOWN) {
        /* Reading itself: the resolver rules this out ("used before its definition"). */
        return TYPE_ERROR;
    }
    if (known != TYPE_NONE) {
        return known;
    }
    k->const_types[symbol] = TYPE_UNKNOWN;
    const ast_node_t *item = ast_get(c->ast, c->names.symbols.items[symbol].decl);
    fn_instance_t *outer = k->inst;
    bool enter_scratch = outer != k->scratch;
    uint32_t saved_depth = k->depth;
    if (enter_scratch) {
        /* Caller call-chain depth must not poison a constant's cached type;
         * nested constant chains still share depth and stay bounded. */
        k->depth = 0;
    }
    k->inst = k->scratch;
    type_id_t type = check_expr(k, item->b);
    /* Keep constant diagnostics in persist so an error in an unreachable `#`
     * read by a reachable pre-declared function is never swallowed;
     * merge_diags() deduplicates if the binding itself is also checked. */
    for (size_t i = 0; i < k->scratch->diags.len && !c->oom; i++) {
        if (!array_push(c->arena, &k->persist, k->scratch->diags.items[i]) ||
            !array_push(c->arena, &k->persist_from, INSTANCE_NONE)) {
            set_oom(k);
        }
    }
    k->scratch->diags.len = 0;
    k->inst = outer;
    if (enter_scratch) {
        k->depth = saved_depth;
    }
    if (type_is_sentinel(type)) {
        type = TYPE_ERROR;
    }
    k->const_types[symbol] = type;
    return type;
}

/*
 * The type of `symbol` as read by the current instance. A pre-declared
 * function (`$ name = (...) { ... }`, in any block) is always ready: its
 * value is its literal, so its type is known before its block runs, from
 * any function that can see it. A `#` constant's type comes from
 * constant_type(). Anything else is read from the instance's own frame:
 * functions are closed, so the resolver binds no other use.
 */
static type_id_t symbol_type(checker_t *k, symbol_id_t symbol) {
    if (symbol == SYMBOL_NONE) {
        return TYPE_ERROR;
    }
    const symbol_t *sym = &k->c->names.symbols.items[symbol];
    if (sym->fn_value != NODE_NONE) {
        type_id_t type = type_fn(&k->c->types, sym->fn_value);
        if (type == TYPE_NONE) {
            set_oom(k);
            return TYPE_ERROR;
        }
        return type;
    }
    if (sym->kind == BIND_HASH && (k->c->names.flags[sym->decl] & RESOLVE_F_CONSTANT) != 0) {
        return constant_type(k, symbol);
    }
    if (sym->fn != k->inst->key.fn.node) {
        /* A rejected `#` constant of an outer function: reported at its binding. */
        return TYPE_ERROR;
    }
    type_id_t type = k->inst->slot_types[sym->slot.index];
    if (type == TYPE_NONE) {
        return TYPE_ERROR;
    }
    if (type == TYPE_UNKNOWN) {
        saw_unknown(k);
    }
    return type;
}

static void check_stmts(checker_t *k, node_id_t block);
static fn_instance_t *specialize(checker_t *k, node_id_t at, node_id_t fn, const type_id_t *args,
                                 uint32_t nargs);

/* Operand rules of a binary operator. */
typedef enum : uint8_t {
    OPS_ARITH,    /* + - * /: matching numeric -> same */
    OPS_INT,      /* % & | ^ << >>: matching integer -> same */
    OPS_LOGIC,    /* && ||: bool -> bool */
    OPS_ORDER,    /* < <= > >=: matching numeric -> bool */
    OPS_EQUALITY, /* == != === !==: matching primitive -> bool */
} op_class_t;

static op_class_t binary_class(token_kind_t op) {
    switch (op) {
    case TOK_PLUS:
    case TOK_MINUS:
    case TOK_STAR:
    case TOK_SLASH:
        return OPS_ARITH;
    case TOK_PERCENT:
    case TOK_AMP:
    case TOK_PIPE:
    case TOK_CARET:
    case TOK_LT_LT:
    case TOK_GT_GT:
        return OPS_INT;
    case TOK_AMP_AMP:
    case TOK_PIPE_PIPE:
        return OPS_LOGIC;
    case TOK_LT:
    case TOK_LT_EQ:
    case TOK_GT:
    case TOK_GT_EQ:
        return OPS_ORDER;
    case TOK_EQ_EQ:
    case TOK_BANG_EQ:
    case TOK_EQ_EQ_EQ:
    case TOK_BANG_EQ_EQ:
        return OPS_EQUALITY;
    default:
        return OPS_EQUALITY;
    }
}

/* True when operand type `type` is allowed for class `cls`. */
static bool class_accepts(op_class_t cls, type_id_t type) {
    switch (cls) {
    case OPS_ARITH:
    case OPS_ORDER:
        return type_is_numeric(type);
    case OPS_INT:
        return type_is_int(type);
    case OPS_LOGIC:
        return type == TYPE_BOOL;
    case OPS_EQUALITY:
        return type_is_primitive(type) || type == TYPE_STR;
    }
    return false;
}

/* What class `cls` needs, for messages. */
static const char *class_needs(op_class_t cls) {
    switch (cls) {
    case OPS_ARITH:
    case OPS_ORDER:
        return "numeric operands";
    case OPS_INT:
        return "integer operands";
    case OPS_LOGIC:
        return "bool operands";
    case OPS_EQUALITY:
        return "integer, float, bool, or str operands";
    }
    return "other operands";
}

/* The operator token's text of binary or unary node `node`. */
static str_t op_text(const checker_t *k, const ast_node_t *node) {
    return ast_token_text(k->c->ast, node->aux_token);
}

/*
 * The untagged integer literal that expression `id` is, through any
 * parentheses and unary minuses (`1`, `-1`, `(-(2))`), or NODE_NONE. Such a
 * literal adopts the integer type its context gives it; see "Literals" in
 * types/check.h. A node the checker does not enter (too deep, unsupported)
 * ends the search with NODE_NONE.
 */
static node_id_t int_literal(const checker_t *k, node_id_t id) {
    const ast_t *ast = k->c->ast;
    for (;;) {
        const ast_node_t *node = ast_get(ast, id);
        if (node == nullptr ||
            (k->c->names.flags[id] & (RESOLVE_F_TOO_DEEP | RESOLVE_F_REJECTED)) != 0 ||
            resolve_unsupported(ast, id) != nullptr) {
            return NODE_NONE;
        }
        if (node->kind == AST_GROUP || (node->kind == AST_UNARY && node->op == TOK_MINUS)) {
            id = node->a;
            continue;
        }
        return type_is_int_literal(ast, id) ? id : NODE_NONE;
    }
}

/*
 * The literal at the bottom of expression `id` (int_literal() found one),
 * in `*negated` whether a minus applies to it directly, which makes it part
 * of the literal's value as in the resolve pass (`-128`; in `-(128)` and
 * `- -128` the outer minus negates a value at run time), and in `*minus`
 * the outermost minus (NODE_NONE without any). Sets `*reported` when the
 * resolve pass reported the literal itself: malformed, or out of range for
 * every type.
 */
static node_id_t literal_chain(const checker_t *k, node_id_t id, bool *negated, node_id_t *minus,
                               bool *reported) {
    const ast_t *ast = k->c->ast;
    bool direct = false;
    *negated = false;
    *minus = NODE_NONE;
    node_id_t at = id;
    for (const ast_node_t *node = ast_get(ast, at); node->kind != AST_NUMBER;
         node = ast_get(ast, at)) {
        direct = node->kind == AST_UNARY;
        if (direct) {
            *minus = *minus == NODE_NONE ? at : *minus;
        }
        at = node->a;
    }
    *negated = direct;
    type_id_t own = TYPE_ERROR;
    *reported = type_check_literal(ast, at, direct, &own) != LITERAL_OK &&
                !type_literal_range_deferred(ast, at, direct);
    return at;
}

/* Records `type` for every node from `id` down to the literal `at`. */
static void set_chain_type(checker_t *k, node_id_t id, node_id_t at, type_id_t type) {
    for (node_id_t node = id;; node = ast_get(k->c->ast, node)->a) {
        set_type(k, node, type);
        if (node == at) {
            break;
        }
    }
}

/*
 * Types the untagged integer literal expression `id` i64 for now, without
 * reporting anything, when what it stands next to is TYPE_UNKNOWN or
 * TYPE_ERROR, so the type it adopts is not known. For TYPE_UNKNOWN the
 * caller has noted saw_unknown(), so the instance is checked again once it
 * is; next to TYPE_ERROR the error was reported and nothing more is. The
 * result is TYPE_ERROR when the resolve pass reported the literal itself.
 */
static type_id_t literal_pending(checker_t *k, node_id_t id) {
    bool negated = false;
    bool reported = false;
    node_id_t minus = NODE_NONE;
    node_id_t at = literal_chain(k, id, &negated, &minus, &reported);
    type_id_t type = reported ? TYPE_ERROR : TYPE_I64;
    set_chain_type(k, id, at, type);
    return type;
}

/*
 * Checks expression `id`, for which int_literal() found an untagged integer
 * literal, as integer type `type`: the value, with a minus directly on it
 * (see literal_chain()), must fit, and any minus needs a signed type.
 * Records `type` (or
 * TYPE_ERROR) for every node from `id` down to the literal and returns it.
 * A literal the resolve pass already reported is TYPE_ERROR silently.
 */
static type_id_t check_literal_as(checker_t *k, node_id_t id, type_id_t type) {
    const ast_t *ast = k->c->ast;
    bool negated = false;
    bool reported = false;
    node_id_t minus = NODE_NONE;
    node_id_t at = literal_chain(k, id, &negated, &minus, &reported);
    char a[32];
    type_id_t result = type;
    if (reported) {
        result = TYPE_ERROR;
    } else if (minus != NODE_NONE && type_is_unsigned_int(type)) {
        REPORT(k, minus, "cannot negate a value of unsigned type %s", tname(k, type, a));
        result = TYPE_ERROR;
    } else if (type_check_literal_as(ast, at, negated, type) != LITERAL_OK) {
        str_t text = ast_node_text(ast, at);
        REPORT(k, at, "literal '%s%.*s' is out of range for %s", negated ? "-" : "", STR_ARG(text),
               tname(k, type, a));
        result = TYPE_ERROR;
    }
    set_chain_type(k, id, at, result);
    return result;
}

static type_id_t check_binary(checker_t *k, node_id_t id, const ast_node_t *node) {
    op_class_t cls = binary_class((token_kind_t)node->op);
    /* Logic, order, and equality give bool whatever went wrong. */
    type_id_t fixed = cls == OPS_ARITH || cls == OPS_INT ? TYPE_NONE : TYPE_BOOL;
    type_id_t failed = fixed != TYPE_NONE ? fixed : TYPE_ERROR;
    type_id_t left = TYPE_ERROR;
    type_id_t right = TYPE_ERROR;
    /*
     * An untagged integer literal on one side adopts the other side's
     * integer type (see "Literals" in types/check.h); against a side still
     * TYPE_UNKNOWN it must not decide the result, so it stays unknown.
     */
    bool literal_left = cls != OPS_LOGIC && int_literal(k, node->a) != NODE_NONE;
    bool literal_right = cls != OPS_LOGIC && int_literal(k, node->b) != NODE_NONE;
    bool adopting = literal_left != literal_right;
    if (adopting) {
        node_id_t literal = literal_left ? node->a : node->b;
        type_id_t other = check_expr(k, literal_left ? node->b : node->a);
        /* Next to an error, the type it would adopt is not known either. */
        type_id_t own = type_is_int(other) ? check_literal_as(k, literal, other)
                        : other == TYPE_UNKNOWN || other == TYPE_ERROR
                            ? literal_pending(k, literal)
                            : check_expr(k, literal);
        left = literal_left ? own : other;
        right = literal_left ? other : own;
    } else {
        left = check_expr(k, node->a);
        right = check_expr(k, node->b);
    }
    str_t op = op_text(k, node);
    char a[32];
    char b[32];
    /*
     * An operand of the wrong class (unit for '+', say) is wrong whatever
     * the other one is, so it is reported even next to an error operand:
     * that is no cascade, and it does not depend on whether the other side
     * was already known to be an error when this check ran.
     */
    type_id_t sides[2] = {left, right};
    for (int i = 0; i < 2; i++) {
        if (sides[i] != TYPE_UNKNOWN && sides[i] != TYPE_ERROR && !class_accepts(cls, sides[i])) {
            if (sides[i] == TYPE_STR) {
                REPORT(k, id, "operator '%.*s' on str is not supported yet", STR_ARG(op));
            } else if (type_is_shape(&k->c->types, sides[i])) {
                REPORT(k, id, "operator '%.*s' on shape %s is not supported yet", STR_ARG(op),
                       tname(k, sides[i], a));
            } else {
                REPORT(k, id, "operator '%.*s' needs %s, found %s", STR_ARG(op), class_needs(cls),
                       tname(k, sides[i], a));
            }
            return failed;
        }
    }
    if (left == TYPE_ERROR || right == TYPE_ERROR) {
        return failed;
    }
    if (left == TYPE_UNKNOWN || right == TYPE_UNKNOWN) {
        saw_unknown(k);
        if (fixed != TYPE_NONE || adopting) {
            return fixed != TYPE_NONE ? fixed : TYPE_UNKNOWN;
        }
        /* The operands must match, so the known one is the result. */
        return left == TYPE_UNKNOWN ? right : left;
    }
    if (left != right) {
        REPORT(k, id, "mismatched operand types for '%.*s': %s and %s (no implicit conversion)",
               STR_ARG(op), tname(k, left, a), tname(k, right, b));
        return failed;
    }
    return fixed != TYPE_NONE ? fixed : left;
}

static type_id_t check_unary(checker_t *k, node_id_t id, const ast_node_t *node) {
    type_id_t operand = TYPE_ERROR;
    const ast_node_t *literal = ast_get(k->c->ast, node->a);
    if (node->op == TOK_MINUS && literal != nullptr && literal->kind == AST_NUMBER) {
        /*
         * `-` on a literal is part of its range, as in the resolve pass. A
         * tagged literal after `-` was rejected there (RESOLVE_F_REJECTED).
         */
        type_id_t type = TYPE_ERROR;
        if (type_check_literal(k->c->ast, node->a, true, &type) == LITERAL_OK) {
            operand = type;
        }
        set_type(k, node->a, operand);
    } else {
        operand = check_expr(k, node->a);
    }
    str_t op = op_text(k, node);
    char a[32];
    if (node->op == TOK_BANG) {
        if (operand == TYPE_UNKNOWN) {
            saw_unknown(k);
        } else if (operand != TYPE_ERROR && operand != TYPE_BOOL) {
            REPORT(k, id, "operator '!' needs a bool operand, found %s", tname(k, operand, a));
        }
        return TYPE_BOOL;
    }
    if (operand == TYPE_ERROR) {
        return TYPE_ERROR;
    }
    if (operand == TYPE_UNKNOWN) {
        saw_unknown(k);
        return TYPE_UNKNOWN;
    }
    if (node->op == TOK_MINUS) {
        if (type_is_signed_int(operand) || type_is_float(operand)) {
            return operand;
        }
        if (type_is_unsigned_int(operand)) {
            REPORT(k, id, "cannot negate a value of unsigned type %s", tname(k, operand, a));
        } else {
            REPORT(k, id, "operator '-' needs a signed integer or float operand, found %s",
                   tname(k, operand, a));
        }
        return TYPE_ERROR;
    }
    if (type_is_int(operand)) {
        return operand;
    }
    REPORT(k, id, "operator '%.*s' needs an integer operand, found %s", STR_ARG(op),
           tname(k, operand, a));
    return TYPE_ERROR;
}

static type_id_t check_cast(checker_t *k, node_id_t id, const ast_node_t *node) {
    type_id_t target = TYPE_NONE;
    if ((node->flags & AST_F_KNOWN_WIDTH) != 0) {
        target = type_from_width_name(ast_node_text(k->c->ast, node->a));
    }
    type_id_t operand = check_expr(k, node->b);
    if (target == TYPE_NONE) {
        /* An unknown tag was reported by the resolve pass. */
        return TYPE_ERROR;
    }
    if (operand == TYPE_UNKNOWN) {
        saw_unknown(k);
    } else if (operand != TYPE_ERROR && !type_is_numeric(operand)) {
        char a[32];
        char b[32];
        REPORT(k, id, "cannot cast %s to %s: casts convert between numeric types only",
               tname(k, operand, a), tname(k, target, b));
    }
    /* The tag says what the result is, so later uses need not cascade. */
    return target;
}

/*
 * Checks a value expression `val_id` stored into field `mem` of shape `sid`
 * (used by both named struct literals and field assignments). Returns the
 * checked value type.
 */
static type_id_t check_field_value(checker_t *k, shape_id_t sid, const shape_member_t *mem,
                                   node_id_t val_id, bool is_assign) {
    const shape_info_t *shape = &k->c->names.shapes.items[sid];
    uint32_t fi = mem->field_index;
    type_id_t ft = k->c->shape_field_types[sid][fi];
    char a[32];
    char b[32];

    if (int_literal(k, val_id) != NODE_NONE) {
        if (type_is_int(ft)) {
            return check_literal_as(k, val_id, ft);
        }
        if (ft == TYPE_UNKNOWN) {
            k->field_saw_literal[sid][fi] = true;
            saw_unknown(k);
            return literal_pending(k, val_id);
        }
        if (ft == TYPE_ERROR) {
            return literal_pending(k, val_id);
        }
    }

    type_id_t vty = check_expr(k, val_id);
    if (vty == TYPE_UNIT) {
        REPORT(k, val_id, "cannot %s field '%.*s' with a value of type unit",
               is_assign ? "assign" : "initialize", STR_ARG(mem->name));
        return TYPE_ERROR;
    }
    if (vty == TYPE_UNKNOWN) {
        saw_unknown(k);
        return TYPE_UNKNOWN;
    }
    if (vty == TYPE_ERROR) {
        return TYPE_ERROR;
    }
    const type_t *vt = type_get(&k->c->types, vty);
    if (vt != nullptr && vt->kind == TYPE_KIND_FN) {
        REPORT(k, val_id, "function-typed fields are not supported yet");
        if (ft == TYPE_UNKNOWN) {
            /* Avoid cascading "cannot infer" once this field has been diagnosed. */
            k->c->shape_field_types[sid][fi] = TYPE_ERROR;
        }
        return TYPE_ERROR;
    }
    if (ft == TYPE_UNKNOWN) {
        k->c->shape_field_types[sid][fi] = vty;
        k->field_progress = true;
        return vty;
    }
    if (ft != TYPE_ERROR && ft != vty) {
        if (is_assign) {
            REPORT(k, val_id, "cannot assign %s to field '%.*s' of shape '%.*s' of type %s",
                   tname(k, vty, a), STR_ARG(mem->name), STR_ARG(shape->name), tname(k, ft, b));
        } else {
            REPORT(k, val_id, "field '%.*s' of shape '%.*s' expects %s, found %s",
                   STR_ARG(mem->name), STR_ARG(shape->name), tname(k, ft, a), tname(k, vty, b));
        }
        return TYPE_ERROR;
    }
    return ft;
}

static type_id_t check_named_struct(checker_t *k, node_id_t id, const ast_node_t *node) {
    shape_id_t sid = k->c->names.shape_of[id];
    if (sid == SHAPE_NONE) {
        const ast_node_t *obj = ast_get(k->c->ast, node->b);
        if (obj != nullptr && obj->kind == AST_OBJECT) {
            node_list_t fields = ast_kids(k->c->ast, node->b);
            for (uint32_t i = 0; i < fields.len; i++) {
                const ast_node_t *f = ast_get(k->c->ast, fields.items[i]);
                if (f != nullptr && f->kind == AST_OBJ_FIELD) {
                    (void)check_expr(k, f->b);
                }
            }
        }
        return TYPE_ERROR;
    }
    const ast_node_t *obj = ast_get(k->c->ast, node->b);
    if (obj != nullptr && obj->kind == AST_OBJECT) {
        node_list_t fields = ast_kids(k->c->ast, node->b);
        for (uint32_t i = 0; i < fields.len; i++) {
            const ast_node_t *f = ast_get(k->c->ast, fields.items[i]);
            if (f == nullptr || f->kind != AST_OBJ_FIELD) {
                continue;
            }
            str_t key = ast_node_text(k->c->ast, f->a);
            const shape_member_t *mem = resolve_find_member(&k->c->names, sid, key);
            if (mem == nullptr || mem->kind != MEMBER_FIELD) {
                (void)check_expr(k, f->b);
                continue;
            }
            (void)check_field_value(k, sid, mem, f->b, false);
        }
    }
    type_id_t sty = type_shape(&k->c->types, sid);
    if (sty == TYPE_NONE) {
        set_oom(k);
        return TYPE_ERROR;
    }
    return sty;
}

/* Types a field read (`AST_FIELD`) or receiver read (`AST_RECEIVER`) outside a call callee. */
static type_id_t check_field_or_receiver(checker_t *k, node_id_t id, const ast_node_t *node) {
    type_id_t base_ty = TYPE_ERROR;
    node_id_t name_node = NODE_NONE;
    if (node->kind == AST_RECEIVER) {
        shape_id_t sid = k->c->names.shape_of[id];
        if (sid == SHAPE_NONE) {
            return TYPE_ERROR;
        }
        base_ty = type_shape(&k->c->types, sid);
        if (base_ty == TYPE_NONE) {
            set_oom(k);
            return TYPE_ERROR;
        }
        if (node->a == NODE_NONE) {
            return base_ty;
        }
        name_node = node->a;
    } else {
        base_ty = check_expr(k, node->a);
        name_node = node->b;
    }
    if (type_is_sentinel(base_ty)) {
        if (base_ty == TYPE_UNKNOWN) {
            saw_unknown(k);
        }
        return base_ty;
    }
    str_t fname = ast_node_text(k->c->ast, name_node);
    if (!type_is_shape(&k->c->types, base_ty)) {
        char a[32];
        REPORT(k, name_node, "cannot access field '%.*s' on value of type %s",
               STR_ARG(fname), tname(k, base_ty, a));
        return TYPE_ERROR;
    }
    shape_id_t sid = type_shape_id(&k->c->types, base_ty);
    const shape_info_t *shape = &k->c->names.shapes.items[sid];
    const shape_member_t *mem = resolve_find_member(&k->c->names, sid, fname);
    if (mem == nullptr) {
        REPORT(k, name_node, "shape '%.*s' has no field or method '%.*s'",
               STR_ARG(shape->name), STR_ARG(fname));
        return TYPE_ERROR;
    }
    if (mem->kind == MEMBER_METHOD) {
        REPORT(k, name_node, "method '%.*s' of shape '%.*s' is not a value (call it with '()')",
               STR_ARG(fname), STR_ARG(shape->name));
        return TYPE_ERROR;
    }
    type_id_t ft = k->c->shape_field_types[sid][mem->field_index];
    if (ft == TYPE_UNKNOWN) {
        saw_unknown(k);
    }
    return ft;
}

/*
 * Checks a method call `x.m(args)` or `.m(args)` whose argument buffer starts
 * at `base` (reserving `base + 0` for the implicit receiver).
 */
static type_id_t check_method_call_at(checker_t *k, node_id_t id, const ast_node_t *node,
                                      size_t base) {
    const ast_node_t *callee = ast_get(k->c->ast, node->a);
    type_id_t recv_ty = TYPE_ERROR;
    node_id_t name_node = NODE_NONE;
    if (callee->kind == AST_RECEIVER) {
        shape_id_t sid = k->c->names.shape_of[node->a];
        if (sid != SHAPE_NONE) {
            recv_ty = type_shape(&k->c->types, sid);
            if (recv_ty == TYPE_NONE) {
                set_oom(k);
                return TYPE_ERROR;
            }
        }
        name_node = callee->a;
    } else {
        recv_ty = check_expr(k, callee->a);
        name_node = callee->b;
    }

    node_list_t args = ast_kids(k->c->ast, id);
    if (!array_reserve(k->c->arena, &k->arg_types, base + 1 + args.len)) {
        set_oom(k);
        return TYPE_ERROR;
    }
    k->arg_types.len = base + 1 + args.len;
    k->arg_types.items[base] = recv_ty;

    bool any_error = false;
    bool any_unknown = false;
    for (uint32_t i = 0; i < args.len; i++) {
        type_id_t type = check_expr(k, args.items[i]);
        k->arg_types.items[base + 1 + i] = type;
        any_error = any_error || type == TYPE_ERROR;
        any_unknown = any_unknown || type == TYPE_UNKNOWN;
    }

    if (recv_ty == TYPE_ERROR) {
        return TYPE_ERROR;
    }
    if (recv_ty == TYPE_UNKNOWN) {
        saw_unknown(k);
        return TYPE_UNKNOWN;
    }
    str_t mname = ast_node_text(k->c->ast, name_node);
    if (!type_is_shape(&k->c->types, recv_ty)) {
        char a[32];
        REPORT(k, name_node, "cannot call method '%.*s' on value of type %s",
               STR_ARG(mname), tname(k, recv_ty, a));
        return TYPE_ERROR;
    }
    shape_id_t sid = type_shape_id(&k->c->types, recv_ty);
    const shape_info_t *shape = &k->c->names.shapes.items[sid];
    const shape_member_t *mem = resolve_find_member(&k->c->names, sid, mname);
    if (mem == nullptr) {
        REPORT(k, name_node, "shape '%.*s' has no method '%.*s'",
               STR_ARG(shape->name), STR_ARG(mname));
        return TYPE_ERROR;
    }
    if (mem->kind != MEMBER_METHOD) {
        REPORT(k, name_node, "'%.*s' of shape '%.*s' is a field, not a method",
               STR_ARG(mname), STR_ARG(shape->name));
        return TYPE_ERROR;
    }
    node_id_t fn = mem->fn_node;
    type_id_t fn_ty = type_fn(&k->c->types, fn);
    if (fn_ty == TYPE_NONE) {
        set_oom(k);
        return TYPE_ERROR;
    }
    set_type(k, node->a, fn_ty);

    uint32_t fi = k->c->names.fn_index[fn];
    if (fi == UINT32_MAX) {
        return TYPE_ERROR;
    }
    const fn_info_t *info = &k->c->names.fns.items[fi];
    if (args.len != info->nparams) {
        REPORT(k, id, "'%.*s.%.*s' takes %" PRIu32 " argument%s, but %" PRIu32 " %s given",
               STR_ARG(shape->name), STR_ARG(mname), info->nparams, info->nparams == 1 ? "" : "s",
               args.len, args.len == 1 ? "was" : "were");
        return TYPE_ERROR;
    }
    for (uint32_t i = 0; i < args.len; i++) {
        if (k->arg_types.items[base + 1 + i] == TYPE_UNIT) {
            REPORT(k, args.items[i], "cannot pass a value of type unit to '%.*s.%.*s'",
                   STR_ARG(shape->name), STR_ARG(mname));
            any_error = true;
        }
    }
    if (any_error) {
        return TYPE_ERROR;
    }
    if (any_unknown) {
        if (info->return_unsupported) {
            saw_unknown(k);
            return TYPE_ERROR;
        }
        saw_unknown(k);
        return TYPE_UNKNOWN;
    }
    fn_instance_t *callee_inst =
        specialize(k, id, fn, k->arg_types.items + base, 1 + args.len);
    if (callee_inst == nullptr) {
        return TYPE_ERROR;
    }
    fn_instance_t *inst = k->inst;
    if (id >= inst->lo && id - inst->lo < inst->count) {
        inst->targets[id - inst->lo] = callee_inst->id;
    }
    if (callee_inst->return_type == TYPE_UNKNOWN) {
        saw_unknown(k);
    }
    return callee_inst->return_type;
}

/*
 * Checks call `id`, whose argument types are at `base` of k->arg_types
 * (see check_call()).
 */
static type_id_t check_call_at(checker_t *k, node_id_t id, const ast_node_t *node, size_t base) {
    if ((k->c->names.flags[id] & RESOLVE_F_BUILTIN_PRINT) != 0) {
        node_list_t args = ast_kids(k->c->ast, id);
        for (uint32_t i = 0; i < args.len; i++) {
            type_id_t aty = check_expr(k, args.items[i]);
            if (args.len != 1) {
                continue;
            }
            if (aty == TYPE_UNKNOWN) {
                saw_unknown(k);
            } else if (aty == TYPE_UNIT) {
                REPORT(k, args.items[i], "cannot print a value of type unit");
            } else if (aty != TYPE_ERROR) {
                const type_t *t = type_get(&k->c->types, aty);
                if (t != nullptr && t->kind == TYPE_KIND_FN) {
                    REPORT(k, args.items[i], "cannot print a function value");
                }
            }
        }
        return TYPE_UNIT;
    }
    const ast_node_t *callee_node = ast_get(k->c->ast, node->a);
    if (callee_node != nullptr &&
        (callee_node->kind == AST_FIELD ||
         (callee_node->kind == AST_RECEIVER && callee_node->a != NODE_NONE))) {
        return check_method_call_at(k, id, node, base);
    }
    /* The callee is a name or an error node; resolve_unsupported() did the rest. */
    type_id_t callee = check_expr(k, node->a);
    node_list_t args = ast_kids(k->c->ast, id);
    if (!array_reserve(k->c->arena, &k->arg_types, base + args.len)) {
        set_oom(k);
        return TYPE_ERROR;
    }
    k->arg_types.len = base + args.len;
    bool any_error = false;
    bool any_unknown = false;
    for (uint32_t i = 0; i < args.len; i++) {
        /* A call in the argument may grow the stack, so index it afresh. */
        type_id_t type = check_expr(k, args.items[i]);
        k->arg_types.items[base + i] = type;
        any_error = any_error || type == TYPE_ERROR;
        any_unknown = any_unknown || type == TYPE_UNKNOWN;
    }
    /* No more checks run before specialize() reads it. */
    const type_id_t *types = args.len > 0 ? k->arg_types.items + base : nullptr;
    if (callee == TYPE_ERROR) {
        return TYPE_ERROR;
    }
    if (callee == TYPE_UNKNOWN) {
        saw_unknown(k);
        return TYPE_UNKNOWN;
    }
    str_t name = ast_node_text(k->c->ast, node->a);
    node_id_t fn = type_fn_node(&k->c->types, callee);
    if (fn == NODE_NONE) {
        char a[32];
        REPORT(k, node->a, "'%.*s' is not a function; it has type %s", STR_ARG(name),
               tname(k, callee, a));
        return TYPE_ERROR;
    }
    uint32_t fi = k->c->names.fn_index[fn];
    if (fi == UINT32_MAX) {
        return TYPE_ERROR;
    }
    const fn_info_t *info = &k->c->names.fns.items[fi];
    if (args.len != info->nparams) {
        REPORT(k, id, "'%.*s' takes %" PRIu32 " argument%s, but %" PRIu32 " %s given",
               STR_ARG(name), info->nparams, info->nparams == 1 ? "" : "s", args.len,
               args.len == 1 ? "was" : "were");
        return TYPE_ERROR;
    }
    for (uint32_t i = 0; i < args.len; i++) {
        if (types[i] == TYPE_UNIT) {
            /* A parameter is a binding, and a unit value cannot be bound. */
            REPORT(k, args.items[i], "cannot pass a value of type unit to '%.*s'", STR_ARG(name));
            any_error = true;
        }
    }
    if (any_error) {
        return TYPE_ERROR;
    }
    if (any_unknown) {
        if (info->return_unsupported) {
            /*
             * Every specialization of this function returns TYPE_ERROR (see
             * new_instance()), so the result is known without the argument
             * types. The re-check with concrete types still specializes, so
             * the callee's own diagnostics are not lost.
             */
            saw_unknown(k);
            return TYPE_ERROR;
        }
        /* Specialize only on concrete types; the re-check will get here. */
        saw_unknown(k);
        return TYPE_UNKNOWN;
    }
    fn_instance_t *callee_inst = specialize(k, id, fn, types, args.len);
    if (callee_inst == nullptr) {
        return TYPE_ERROR;
    }
    fn_instance_t *inst = k->inst;
    if (id >= inst->lo && id - inst->lo < inst->count) {
        inst->targets[id - inst->lo] = callee_inst->id;
    }
    if (callee_inst->return_type == TYPE_UNKNOWN) {
        saw_unknown(k);
    }
    return callee_inst->return_type;
}

/*
 * Checks call `id`. Its argument types sit on top of k->arg_types while it
 * is checked and are given back as it returns, whichever way it returns.
 */
static type_id_t check_call(checker_t *k, node_id_t id, const ast_node_t *node) {
    size_t base = k->arg_types.len;
    type_id_t result = check_call_at(k, id, node, base);
    k->arg_types.len = base;
    return result;
}

/* The type of expression `id`, without recording it. */
static type_id_t expr_type(checker_t *k, node_id_t id, const ast_node_t *node) {
    switch (node->kind) {
    case AST_NUMBER:
    case AST_TAGGED: {
        type_id_t type = TYPE_ERROR;
        if (type_check_literal(k->c->ast, id, false, &type) == LITERAL_OK) {
            return type;
        }
        if (type_literal_range_deferred(k->c->ast, id, false)) {
            /* Nothing gave it a wider type, so it is i64 here, and too big. */
            str_t text = ast_node_text(k->c->ast, id);
            REPORT(k, id, "literal '%.*s' is out of range for i64", STR_ARG(text));
        }
        return TYPE_ERROR;
    }
    case AST_TRUE:
    case AST_FALSE:
        return TYPE_BOOL;
    case AST_STRING:
        return TYPE_STR;
    case AST_IDENT:
        return symbol_type(k, k->c->names.symbol_of[id]);
    case AST_GROUP:
        return check_expr(k, node->a);
    case AST_UNARY:
        return check_unary(k, id, node);
    case AST_BINARY:
        return check_binary(k, id, node);
    case AST_CAST:
        return check_cast(k, id, node);
    case AST_CALL:
        return check_call(k, id, node);
    case AST_FIELD:
    case AST_RECEIVER:
        return check_field_or_receiver(k, id, node);
    case AST_NAMED_STRUCT:
        return check_named_struct(k, id, node);
    case AST_FUNCTION: {
        type_id_t type = type_fn(&k->c->types, id);
        if (type == TYPE_NONE) {
            set_oom(k);
            return TYPE_ERROR;
        }
        return type;
    }
    default:
        /* AST_ERROR, and kinds the resolve pass reported as unsupported. */
        return TYPE_ERROR;
    }
}

/* Checks expression `id`, records its type, and returns it. */
static type_id_t check_expr(checker_t *k, node_id_t id) {
    const ast_node_t *node = ast_get(k->c->ast, id);
    if (node == nullptr) {
        return TYPE_ERROR;
    }
    type_id_t type = TYPE_ERROR;
    bool skip = k->c->oom ||
                (k->c->names.flags[id] & (RESOLVE_F_TOO_DEEP | RESOLVE_F_REJECTED)) != 0 ||
                resolve_unsupported(k->c->ast, id) != nullptr;
    if (!skip && enter(k, id)) {
        type = expr_type(k, id, node);
        leave(k);
    }
    set_type(k, id, type);
    return type;
}

/* Checks a condition, which must be bool. */
static void check_cond(checker_t *k, node_id_t id) {
    type_id_t type = check_expr(k, id);
    if (!type_is_sentinel(type) && type != TYPE_BOOL) {
        char a[32];
        REPORT(k, id, "condition must be bool, found %s", tname(k, type, a));
    }
}

/* Checks a block's statements. Scopes were the resolve pass's concern. */
static void check_block(checker_t *k, node_id_t id) {
    const ast_node_t *node = ast_get(k->c->ast, id);
    if (node != nullptr && node->kind == AST_BLOCK) {
        check_stmts(k, id);
    }
}

/* Reports at `at` when a value of type `value` cannot be stored in `target`. */
static void check_assign_types(checker_t *k, node_id_t at, symbol_id_t symbol, type_id_t target,
                               type_id_t value) {
    if (type_is_sentinel(target) || type_is_sentinel(value) || target == value) {
        return;
    }
    char a[32];
    char b[32];
    const symbol_t *sym = &k->c->names.symbols.items[symbol];
    REPORT(k, at, "cannot assign %s to '%.*s' of type %s", tname(k, value, a),
           STR_ARG(sym->name), tname(k, target, b));
}

/*
 * Checks `value`, assigned to a binding of type `target`: an untagged
 * integer literal adopts the target's integer type.
 */
static type_id_t check_assigned(checker_t *k, node_id_t value, type_id_t target) {
    if (int_literal(k, value) != NODE_NONE) {
        if (type_is_int(target)) {
            return check_literal_as(k, value, target);
        }
        if (target == TYPE_UNKNOWN) {
            saw_unknown(k);
            return literal_pending(k, value);
        }
        if (target == TYPE_ERROR) {
            return literal_pending(k, value);
        }
    }
    return check_expr(k, value);
}

/* Checks one item of a `$`, `~`, or `#` statement. */
static void check_bind_item(checker_t *k, node_id_t id) {
    const ast_node_t *item = ast_get(k->c->ast, id);
    if (item == nullptr || item->kind != AST_BIND_ITEM) {
        return;
    }
    symbol_id_t symbol = k->c->names.symbol_of[id];
    if ((k->c->names.flags[id] & RESOLVE_F_ASSIGN) != 0) {
        type_id_t target = symbol_type(k, symbol);
        type_id_t value = check_assigned(k, item->b, target);
        set_type(k, id, target);
        check_assign_types(k, id, symbol, target, value);
        return;
    }
    type_id_t type = item->b == NODE_NONE ? TYPE_ERROR : check_expr(k, item->b);
    if (type == TYPE_UNIT) {
        /* Nothing can use a unit value, so binding one is a mistake. */
        str_t name = ast_node_text(k->c->ast, item->a);
        REPORT(k, item->b, "cannot bind a value of type unit to '%.*s'", STR_ARG(name));
        type = TYPE_ERROR;
    }
    if (symbol != SYMBOL_NONE) {
        const symbol_t *sym = &k->c->names.symbols.items[symbol];
        if (sym->fn == k->inst->key.fn.node) {
            k->inst->slot_types[sym->slot.index] = type;
        }
    }
    set_type(k, id, type);
}

/*
 * Checks `^ value` where `value` is an untagged integer literal: it adopts
 * the return type when that is a known integer type. While the return type
 * is still unknown the literal does not decide it, since another `^` may
 * give a narrower one (`^ 1` before `^ n` with n i32): the check records
 * that it saw one and, once every `^` has a type or none can get one, an
 * otherwise unknown return type is i64. The literal is typed i64 for now,
 * and saw_unknown() gets it checked again with the final type. Next to a
 * TYPE_ERROR return type it adopts nothing and reports nothing.
 */
static void check_literal_return(checker_t *k, node_id_t id, node_id_t value);

/* Folds the type of one `^` into the current instance's return type. */
static void check_return(checker_t *k, node_id_t id, type_id_t type) {
    fn_instance_t *inst = k->inst;
    if (type == TYPE_ERROR) {
        inst->returned_error = true;
        return;
    }
    if (type == TYPE_UNKNOWN) {
        inst->returned_unknown = true;
        saw_unknown(k);
        return;
    }
    if (inst->return_type == TYPE_UNKNOWN) {
        inst->return_type = type;
    } else if (inst->return_type != TYPE_ERROR && inst->return_type != type) {
        char a[32];
        char b[32];
        const char *who = fn_label(k, inst);
        REPORT(k, id, "return type mismatch: this '^' returns %s, but %s returns %s",
               tname(k, type, a), who, tname(k, inst->return_type, b));
    }
}

static void check_literal_return(checker_t *k, node_id_t id, node_id_t value) {
    fn_instance_t *inst = k->inst;
    if (inst->return_type == TYPE_ERROR) {
        /*
         * Next to an error return type (an option- or result-shaped
         * function, say) the type the literal would adopt is not known
         * either, so a value too big for i64 is not reported: it might be
         * a ui64.
         */
        (void)literal_pending(k, value);
        return;
    }
    if (type_is_int(inst->return_type)) {
        if (check_literal_as(k, value, inst->return_type) == TYPE_ERROR) {
            inst->returned_error = true;
        }
        return;
    }
    if (inst->return_type == TYPE_UNKNOWN) {
        /*
         * Nothing is reported yet, not even a value too big for i64: the
         * return type may still be ui64. The check that knows it runs next.
         */
        if (literal_pending(k, value) == TYPE_ERROR) {
            inst->returned_error = true;
            return;
        }
        inst->returned_literal = true;
        saw_unknown(k);
        return;
    }
    check_return(k, id, check_expr(k, value));
}

static void check_match(checker_t *k, node_id_t id, const ast_node_t *node) {
    type_id_t subject = check_expr(k, node->a);
    char a[32];
    char b[32];
    if (!type_is_sentinel(subject) && !type_is_primitive(subject) && subject != TYPE_STR) {
        if (type_is_shape(&k->c->types, subject)) {
            REPORT(k, node->a, "matching on shape %s is not supported yet",
                   tname(k, subject, a));
        } else {
            REPORT(k, node->a, "cannot match on a value of type %s", tname(k, subject, a));
        }
        subject = TYPE_ERROR;
    }
    node_list_t arms = ast_kids(k->c->ast, id);
    for (uint32_t i = 0; i < arms.len; i++) {
        const ast_node_t *arm = ast_get(k->c->ast, arms.items[i]);
        if (arm == nullptr ||
            (k->c->names.flags[arms.items[i]] & RESOLVE_F_UNREACHABLE) != 0 ||
            resolve_unsupported(k->c->ast, arms.items[i]) != nullptr) {
            continue;
        }
        if (arm->kind == AST_ARM_COND) {
            node_list_t conds = ast_kids(k->c->ast, arms.items[i]);
            for (uint32_t j = 0; j < conds.len; j++) {
                /* An untagged integer literal adopts the matched value's integer type. */
                type_id_t type = check_assigned(k, conds.items[j], subject);
                if (!type_is_sentinel(subject) && !type_is_sentinel(type) && type != subject) {
                    REPORT(k, conds.items[j],
                           "match arm value has type %s, but the matched value has type %s",
                           tname(k, type, a), tname(k, subject, b));
                }
            }
        } else if ((arm->kind == AST_ARM_PIPE || arm->kind == AST_ARM_FALSE) &&
                   !type_is_sentinel(subject) && subject != TYPE_BOOL) {
            REPORT(k, arms.items[i], "'%s' arm matches a bool, but the matched value has type %s",
                   arm->kind == AST_ARM_PIPE ? "|" : "_", tname(k, subject, a));
        }
        check_block(k, arm->a);
    }
}

/* Checks a field assignment (`~ x.f = v`, `~ x.a.b = v`, `~ .f = v`, etc.). */
static void check_field_assign(checker_t *k, const ast_node_t *node) {
    array_t(node_id_t) path = {0};
    node_id_t cur_id = node->a;
    const ast_node_t *cur = ast_get(k->c->ast, cur_id);
    while (cur != nullptr && cur->kind == AST_FIELD) {
        if (!array_push(k->c->arena, &path, cur_id)) {
            set_oom(k);
            return;
        }
        cur_id = cur->a;
        cur = ast_get(k->c->ast, cur_id);
    }
    if (cur == nullptr || cur->kind == AST_ERROR) {
        (void)check_expr(k, node->b);
        return;
    }

    type_id_t cur_ty = TYPE_ERROR;
    shape_id_t last_sid = SHAPE_NONE;
    const shape_member_t *last_mem = nullptr;

    if (cur->kind == AST_RECEIVER) {
        shape_id_t sid = k->c->names.shape_of[cur_id];
        if (sid == SHAPE_NONE || cur->a == NODE_NONE) {
            (void)check_expr(k, node->b);
            return;
        }
        cur_ty = type_shape(&k->c->types, sid);
        if (cur_ty == TYPE_NONE) {
            set_oom(k);
            return;
        }
        str_t fname = ast_node_text(k->c->ast, cur->a);
        const shape_info_t *shape = &k->c->names.shapes.items[sid];
        const shape_member_t *mem = resolve_find_member(&k->c->names, sid, fname);
        if (mem == nullptr) {
            REPORT(k, cur->a, "shape '%.*s' has no field '%.*s'", STR_ARG(shape->name),
                   STR_ARG(fname));
            (void)check_expr(k, node->b);
            return;
        }
        if (mem->kind == MEMBER_METHOD) {
            REPORT(k, cur->a, "'%.*s' of shape '%.*s' is a method, not a field", STR_ARG(fname),
                   STR_ARG(shape->name));
            (void)check_expr(k, node->b);
            return;
        }
        if (mem->bind_kind != BIND_TILDE) {
            const char *why = mem->bind_kind == BIND_HASH ? "it is a constant bound with '#'"
                                                          : "it is immutable, bound with '$'";
            REPORT(k, cur->a, "cannot assign to field '%.*s' of shape '%.*s': %s",
                   STR_ARG(fname), STR_ARG(shape->name), why);
        }
        last_sid = sid;
        last_mem = mem;
        cur_ty = k->c->shape_field_types[sid][mem->field_index];
        set_type(k, cur_id, cur_ty);
    } else if (cur->kind == AST_IDENT) {
        cur_ty = symbol_type(k, k->c->names.symbol_of[cur_id]);
        set_type(k, cur_id, cur_ty);
    } else {
        /* Temporary receiver: already diagnosed in resolve. */
        (void)check_expr(k, node->b);
        return;
    }

    for (size_t i = path.len; i-- > 0;) {
        node_id_t step_id = path.items[i];
        const ast_node_t *step = ast_get(k->c->ast, step_id);
        str_t fname = ast_node_text(k->c->ast, step->b);
        if (type_is_sentinel(cur_ty)) {
            if (cur_ty == TYPE_UNKNOWN) {
                saw_unknown(k);
            }
            (void)check_expr(k, node->b);
            return;
        }
        if (!type_is_shape(&k->c->types, cur_ty)) {
            char a[32];
            REPORT(k, step->b, "cannot access field '%.*s' on value of type %s",
                   STR_ARG(fname), tname(k, cur_ty, a));
            (void)check_expr(k, node->b);
            return;
        }
        shape_id_t sid = type_shape_id(&k->c->types, cur_ty);
        const shape_info_t *shape = &k->c->names.shapes.items[sid];
        const shape_member_t *mem = resolve_find_member(&k->c->names, sid, fname);
        if (mem == nullptr) {
            REPORT(k, step->b, "shape '%.*s' has no field '%.*s'", STR_ARG(shape->name),
                   STR_ARG(fname));
            (void)check_expr(k, node->b);
            return;
        }
        if (mem->kind == MEMBER_METHOD) {
            REPORT(k, step->b, "'%.*s' of shape '%.*s' is a method, not a field", STR_ARG(fname),
                   STR_ARG(shape->name));
            (void)check_expr(k, node->b);
            return;
        }
        if (mem->bind_kind != BIND_TILDE) {
            const char *why = mem->bind_kind == BIND_HASH ? "it is a constant bound with '#'"
                                                          : "it is immutable, bound with '$'";
            REPORT(k, step->b, "cannot assign to field '%.*s' of shape '%.*s': %s",
                   STR_ARG(fname), STR_ARG(shape->name), why);
        }
        last_sid = sid;
        last_mem = mem;
        cur_ty = k->c->shape_field_types[sid][mem->field_index];
        set_type(k, step_id, cur_ty);
    }

    if (last_mem != nullptr) {
        (void)check_field_value(k, last_sid, last_mem, node->b, true);
    } else {
        (void)check_expr(k, node->b);
    }
}

static void check_shape_methods(checker_t *k, node_id_t stmt_id) {
    (void)k;
    (void)stmt_id;
    /* Method bodies are checked lazily on first call, just like free functions. */
}

static void check_stmt(checker_t *k, node_id_t id) {
    const ast_node_t *node = ast_get(k->c->ast, id);
    if (node == nullptr || k->c->oom || resolve_unsupported(k->c->ast, id) != nullptr) {
        return;
    }
    if ((k->c->names.flags[id] & RESOLVE_F_TOO_DEEP) != 0 || !enter(k, id)) {
        /*
         * Too deep, and reported once: what the statement returns is not
         * known, so the return type becomes TYPE_ERROR rather than what
         * the `^` checked so far give (unit with none).
         */
        k->inst->returned_error = true;
        return;
    }
    switch (node->kind) {
    case AST_PERCENT_SHAPE:
    case AST_AT_SHAPE:
        check_shape_methods(k, id);
        break;
    case AST_EXPR_STMT:
        check_expr(k, node->a);
        break;
    case AST_TILDE_BIND:
    case AST_DOLLAR_BIND:
    case AST_HASH_BIND: {
        node_list_t items = ast_kids(k->c->ast, id);
        for (uint32_t i = 0; i < items.len && !k->c->oom; i++) {
            check_bind_item(k, items.items[i]);
        }
        break;
    }
    case AST_ASSIGN: {
        const ast_node_t *target_node = ast_get(k->c->ast, node->a);
        if (target_node != nullptr &&
            (target_node->kind == AST_FIELD || target_node->kind == AST_RECEIVER)) {
            check_field_assign(k, node);
            break;
        }
        if ((k->c->names.flags[node->a] & RESOLVE_F_ASSIGN) == 0) {
            check_expr(k, node->b);
            break;
        }
        symbol_id_t symbol = k->c->names.symbol_of[node->a];
        type_id_t target = symbol_type(k, symbol);
        type_id_t value = check_assigned(k, node->b, target);
        set_type(k, node->a, target);
        check_assign_types(k, id, symbol, target, value);
        break;
    }
    case AST_IF:
        check_cond(k, node->a);
        check_block(k, node->b);
        break;
    case AST_ELSE:
        if (node->a != NODE_NONE) {
            check_cond(k, node->a);
        }
        check_block(k, node->b);
        break;
    case AST_RETURN:
        /*
         * `^ value` returns the value; a bare `^` returns unit (with a
         * `^ value` too it would be "none", and the return type is
         * TYPE_ERROR already: see fn_info_t.return_unsupported).
         */
        if (node->a != NODE_NONE && int_literal(k, node->a) != NODE_NONE) {
            check_literal_return(k, id, node->a);
        } else {
            check_return(k, id, node->a == NODE_NONE ? TYPE_UNIT : check_expr(k, node->a));
        }
        break;
    case AST_LOOP:
        if (node->b != NODE_NONE) {
            check_cond(k, node->b);
        }
        check_block(k, node->c);
        break;
    case AST_MATCH:
        check_match(k, id, node);
        break;
    default:
        /*
         * AST_BREAK and AST_CONTINUE have no types; AST_ERROR and the `!`
         * error return (AST_ERR_RETURN) were reported by the resolve pass.
         */
        break;
    }
    leave(k);
}

/*
 * Checks the statements of `block` that can run: the resolve pass flags
 * the first unreachable one (RESOLVE_F_UNREACHABLE), and it and the rest
 * of the block are not checked, so they add nothing to the return type.
 */
static void check_stmts(checker_t *k, node_id_t block) {
    node_list_t stmts = ast_kids(k->c->ast, block);
    for (uint32_t i = 0; i < stmts.len && !k->c->oom; i++) {
        if (k->c->names.flags[stmts.items[i]] & RESOLVE_F_UNREACHABLE) {
            break;
        }
        check_stmt(k, stmts.items[i]);
    }
}


/*
 * Gives `inst` the return type TYPE_ERROR, keeping the diagnostics of its
 * latest check in `kept`, where later checks cannot clear them. They explain
 * the error, and a return type is final once known, but a later check of
 * the body can stop reporting them: in
 *
 *   $ f = (n) {
 *     ^ f(n) + 2.5 + 1
 *   }
 *
 * the first check already reports "f64 and i64" (`f(n) + 2.5` takes the
 * f64 of its known operand) and f returns TYPE_ERROR; the next
 * one sees TYPE_ERROR from `f(n)`, and errors do not cascade, so it reports
 * nothing. Without this, f's callers would hold errors no message explains.
 */
static void fail_return(checker_t *k, fn_instance_t *inst) {
    inst->return_type = TYPE_ERROR;
    for (size_t i = 0; i < inst->diags.len; i++) {
        if (!array_push(k->c->arena, &inst->kept, inst->diags.items[i])) {
            set_oom(k);
            return;
        }
    }
}

/*
 * One check of `inst`'s body: starts its tables and diagnostics over, binds
 * the parameters, walks the statements, and settles the return type.
 */
static void check_pass(checker_t *k, fn_instance_t *inst) {
    const fn_info_t *info = inst_info(k, inst);
    fn_instance_t *outer = k->inst;
    k->inst = inst;

    fill_u32(inst->types, inst->count, TYPE_NONE);
    fill_u32(inst->targets, inst->count, INSTANCE_NONE);
    fill_u32(inst->slot_types, inst->nslots, TYPE_NONE);
    inst->diags.len = 0;
    inst->saw_unknown = false;
    inst->returned_unknown = false;
    inst->returned_error = false;
    inst->returned_literal = false;

    const resolve_t *names = &k->c->names;
    if (is_main(inst)) {
        /* The file's statements, like a block's: see check_stmts(). */
        check_stmts(k, 0);
    } else {
        uint32_t param_base = 0;
        if (info->is_method && inst->key.nargs > 0) {
            if (info->recv_sym != SYMBOL_NONE) {
                const symbol_t *rsym = &names->symbols.items[info->recv_sym];
                inst->slot_types[rsym->slot.index] = inst->key.args[0];
            }
            param_base = 1;
        }
        node_list_t params = ast_kids(k->c->ast, info->node);
        for (uint32_t i = 0; i < params.len && param_base + i < inst->key.nargs; i++) {
            symbol_id_t symbol = names->symbol_of[params.items[i]];
            if (symbol != SYMBOL_NONE && names->symbols.items[symbol].decl == params.items[i]) {
                inst->slot_types[names->symbols.items[symbol].slot.index] =
                    inst->key.args[param_base + i];
            }
            set_type(k, params.items[i], inst->key.args[param_base + i]);
        }
        check_block(k, info->body);
    }

    if (inst->return_type == TYPE_UNKNOWN && !inst->returned_unknown) {
        /*
         * Every `^` was checked and none gave a type: only untagged integer
         * literals did, and they default to i64 (check_literal_return()); or
         * one was already diagnosed (do not also call it uninferable); or
         * a plain method with no `^` falls off and returns its receiver `.`;
         * or there is no `^` with a value and the body returns unit. While some
         * `^` is still unknown nothing is decided here: a later check may
         * give it a type, and resolve_unknown_returns() decides for the rest.
         */
        if (inst->returned_literal) {
            inst->return_type = TYPE_I64;
        } else if (inst->returned_error) {
            fail_return(k, inst);
        } else if (info->is_method && inst->key.nargs > 0) {
            inst->return_type = inst->key.args[0];
        } else {
            inst->return_type = TYPE_UNIT;
        }
    }
    /*
     * A body that returns values and can also reach its end, where it
     * returns none, is option-shaped: the resolve pass reports it, and its
     * instances get TYPE_ERROR from the start (fn_info_t.return_unsupported),
     * so there is nothing left to report here.
     */
    k->inst = outer;
}

/*
 * Checks `inst`. If the first pass saw TYPE_UNKNOWN but still resolved
 * `return_type`, run a second pass at once so recursive calls inside the
 * body see the resolved type.
 */
static void run_passes(checker_t *k, fn_instance_t *inst) {
    type_id_t before = inst->return_type;
    inst->state = INST_CHECKING;
    check_pass(k, inst);
    if (inst->saw_unknown && before == TYPE_UNKNOWN && inst->return_type != TYPE_UNKNOWN &&
        !k->c->oom) {
        check_pass(k, inst);
    }
    inst->state = INST_DONE;
}


/* Checks a new instance, counting the nested specialization as depth. */
static void check_new_instance(checker_t *k, fn_instance_t *inst, node_id_t at) {
    if (!enter(k, at)) {
        inst->return_type = TYPE_ERROR;
        inst->state = INST_DONE;
        return;
    }
    run_passes(k, inst);
    leave(k);
}

/* Builds the key bytes of (fn, args) into k->key. Returns false on OOM. */
static bool build_key(checker_t *k, node_id_t fn, const type_id_t *args, uint32_t nargs,
                      str_t *out) {
    k->key.len = 0;
    if (!array_reserve(k->c->arena, &k->key, (size_t)nargs + 1)) {
        return false;
    }
    k->key.items[0] = fn;
    for (uint32_t i = 0; i < nargs; i++) {
        k->key.items[1 + i] = args[i];
    }
    k->key.len = (size_t)nargs + 1;
    *out = (str_t){.ptr = (const char *)k->key.items, .len = k->key.len * sizeof(uint32_t)};
    return true;
}


/* Creates and registers the instance of `fn` for `args`, unchecked. NULL on OOM. */
static fn_instance_t *new_instance(checker_t *k, node_id_t fn, const type_id_t *args,
                                   uint32_t nargs, str_t key) {
    check_t *c = k->c;
    uint32_t info_index = c->names.fn_index[fn];
    const fn_info_t *info = &c->names.fns.items[info_index];
    fn_instance_t *inst = arena_new(c->arena, fn_instance_t);
    uint32_t *copy = alloc_u32(c->arena, nargs);
    if (inst == nullptr || copy == nullptr || c->instances.len >= (size_t)INSTANCE_NONE) {
        set_oom(k);
        return nullptr;
    }
    for (uint32_t i = 0; i < nargs; i++) {
        copy[i] = args[i];
    }
    *inst = (fn_instance_t){
        .id = (instance_id_t)c->instances.len,
        .key = {.fn = {.node = fn}, .args = copy, .nargs = nargs},
        .fn_info = info_index,
        /* specialize() fills in the call; `<main>` has none. */
        .caller = INSTANCE_NONE,
        .outer = INSTANCE_NONE,
        .state = INST_CHECKING,
        /* See fn_info_t.return_unsupported: the resolve pass reported why. */
        .return_type = info->return_unsupported ? TYPE_ERROR : TYPE_UNKNOWN,
        .lo = info->lo,
        .count = info->hi - info->lo + 1,
        .nslots = info->nslots,
    };
    inst->types = alloc_u32(c->arena, inst->count);
    inst->targets = alloc_u32(c->arena, inst->count);
    inst->slot_types = alloc_u32(c->arena, inst->nslots);
    if (inst->types == nullptr || inst->targets == nullptr || inst->slot_types == nullptr ||
        !array_push(c->arena, &c->instances, inst) || !map_put(&c->index, key, inst)) {
        set_oom(k);
        return nullptr;
    }
    /* Filled again by every check_pass(); filled here so they are never unset. */
    fill_u32(inst->types, inst->count, TYPE_NONE);
    fill_u32(inst->targets, inst->count, INSTANCE_NONE);
    fill_u32(inst->slot_types, inst->nslots, TYPE_NONE);
    return inst;
}

/*
 * Returns the instance of `fn` for `args`, creating and checking it on
 * first use. A call that finds an instance still being checked gets it as
 * it is, return type TYPE_UNKNOWN included. NULL on OOM.
 */
static fn_instance_t *specialize(checker_t *k, node_id_t at, node_id_t fn, const type_id_t *args,
                                 uint32_t nargs) {
    str_t key = {0};
    if (!build_key(k, fn, args, nargs, &key)) {
        set_oom(k);
        return nullptr;
    }
    void *found = nullptr;
    if (map_lookup(&k->c->index, key, &found)) {
        return found;
    }
    if (k->c->instances.len >= CHECK_MAX_INSTANCES) {
        if (!k->limit_reported) {
            REPORT_PERSIST(k, k->inst, at,
                           "too many specializations to check (more than %" PRIu32 ")",
                           CHECK_MAX_INSTANCES);
            k->limit_reported = true;
        }
        return nullptr;
    }
    fn_instance_t *inst = new_instance(k, fn, args, nargs, key);
    if (inst != nullptr) {
        /* The call chain for notes; see "Notes" in types/check.h. */
        const fn_instance_t *caller = k->inst;
        inst->called_at = at;
        inst->caller = caller->id;
        inst->chain = caller->chain + 1;
        inst->outer = is_main(caller) ? inst->id : caller->outer;
        check_new_instance(k, inst, at);
    }
    return inst;
}

/* Ensures k->scratch is allocated (used for constant and field-default checks). */
static bool ensure_scratch(checker_t *k) {
    check_t *c = k->c;
    if (k->scratch != nullptr) {
        return true;
    }
    fn_instance_t *scratch = arena_new(c->arena, fn_instance_t);
    if (scratch == nullptr) {
        set_oom(k);
        return false;
    }
    *scratch = *k->main;
    scratch->types = alloc_u32(c->arena, scratch->count);
    scratch->targets = alloc_u32(c->arena, scratch->count);
    scratch->slot_types = alloc_u32(c->arena, scratch->nslots);
    scratch->diags = (diag_array_t){0};
    scratch->kept = (diag_array_t){0};
    if (scratch->types == nullptr || scratch->targets == nullptr ||
        scratch->slot_types == nullptr) {
        set_oom(k);
        return false;
    }
    fill_u32(scratch->slot_types, scratch->nslots, TYPE_NONE);
    k->scratch = scratch;
    return true;
}

/* Allocates shape field type tables and evaluates default field initializers. */
static bool init_shape_fields(checker_t *k) {
    check_t *c = k->c;
    size_t nshapes = c->names.shapes.len;
    if (nshapes == 0) {
        return true;
    }
    c->shape_field_types = arena_alloc_zeroed(c->arena, nshapes * sizeof *c->shape_field_types);
    k->field_saw_literal = arena_alloc_zeroed(c->arena, nshapes * sizeof *k->field_saw_literal);
    if (c->shape_field_types == nullptr || k->field_saw_literal == nullptr) {
        set_oom(k);
        return false;
    }
    for (size_t s = 0; s < nshapes; s++) {
        const shape_info_t *shape = &c->names.shapes.items[s];
        if (shape->nfields == 0) {
            continue;
        }
        c->shape_field_types[s] = alloc_u32(c->arena, shape->nfields);
        k->field_saw_literal[s] = arena_alloc_zeroed(c->arena, shape->nfields * sizeof(bool));
        if (c->shape_field_types[s] == nullptr || k->field_saw_literal[s] == nullptr) {
            set_oom(k);
            return false;
        }
        fill_u32(c->shape_field_types[s], shape->nfields, TYPE_UNKNOWN);
    }
    if (!ensure_scratch(k)) {
        return false;
    }
    for (size_t s = 0; s < nshapes && !c->oom; s++) {
        const shape_info_t *shape = &c->names.shapes.items[s];
        for (size_t m = 0; m < shape->members.len && !c->oom; m++) {
            const shape_member_t *mem = &shape->members.items[m];
            if (mem->kind != MEMBER_FIELD || !mem->has_default ||
                mem->default_expr == NODE_NONE) {
                continue;
            }
            fn_instance_t *outer = k->inst;
            k->inst = k->scratch;
            k->scratch->diags.len = 0;
            type_id_t ty = check_expr(k, mem->default_expr);
            for (size_t d = 0; d < k->scratch->diags.len && !c->oom; d++) {
                if (!array_push(c->arena, &k->persist, k->scratch->diags.items[d]) ||
                    !array_push(c->arena, &k->persist_from, INSTANCE_NONE)) {
                    set_oom(k);
                }
            }
            k->scratch->diags.len = 0;
            k->inst = outer;
            if (ty == TYPE_UNIT) {
                REPORT_PERSIST(k, nullptr, mem->default_expr,
                               "field '%.*s' of shape '%.*s' cannot have type unit",
                               STR_ARG(mem->name), STR_ARG(shape->name));
                ty = TYPE_ERROR;
            } else {
                const type_t *dt = type_get(&c->types, ty);
                if (dt != nullptr && dt->kind == TYPE_KIND_FN) {
                    REPORT_PERSIST(k, nullptr, mem->default_expr,
                                   "function-typed fields are not supported yet");
                    ty = TYPE_ERROR;
                }
            }
            if (type_is_sentinel(ty)) {
                ty = TYPE_ERROR;
            }
            c->shape_field_types[s][mem->field_index] = ty;
        }
    }
    return !c->oom;
}

/* Detects value-containment cycles among shapes using 3-color DFS. */
static bool shape_cycle_dfs(checker_t *k, shape_id_t sid, uint8_t *color) {
    color[sid] = 1;
    shape_info_t *shape = &k->c->names.shapes.items[sid];
    bool in_cycle = false;
    for (size_t m = 0; m < shape->members.len; m++) {
        const shape_member_t *mem = &shape->members.items[m];
        if (mem->kind != MEMBER_FIELD) {
            continue;
        }
        type_id_t ft = k->c->shape_field_types[sid][mem->field_index];
        if (!type_is_shape(&k->c->types, ft)) {
            continue;
        }
        shape_id_t child = type_shape_id(&k->c->types, ft);
        if (color[child] == 1) {
            in_cycle = true;
        } else if (color[child] == 0 && shape_cycle_dfs(k, child, color)) {
            in_cycle = true;
        }
    }
    color[sid] = 2;
    if (in_cycle && !shape->cyclic) {
        shape->cyclic = true;
        REPORT_PERSIST(k, nullptr, shape->decl, "shape '%.*s' contains itself by value",
                       STR_ARG(shape->name));
    }
    return in_cycle;
}

static void check_shape_cycles(checker_t *k) {
    size_t nshapes = k->c->names.shapes.len;
    if (nshapes == 0) {
        return;
    }
    uint8_t *color = arena_alloc_zeroed(k->c->arena, nshapes);
    if (color == nullptr) {
        set_oom(k);
        return;
    }
    for (size_t s = 0; s < nshapes && !k->c->oom; s++) {
        if (color[s] == 0) {
            (void)shape_cycle_dfs(k, (shape_id_t)s, color);
        }
    }
}

/*
 * Repeats check_pass() on instances that saw TYPE_UNKNOWN (callees before
 * callers) until no return type or shape field type changes and no new
 * instance is created.
 * When stuck, settles any unknown shape field that saw an untagged integer
 * literal to i64, then unknown instances with an untagged literal `^` to
 * i64 or an already-diagnosed `^` to TYPE_ERROR; whatever remains unknown
 * reports one "cannot infer" error and gets TYPE_ERROR, followed by another
 * fixpoint pass so callers do not cascade.
 */
static void resolve_unknown_returns(checker_t *k) {
    check_t *c = k->c;
    for (size_t round = 0; round <= (size_t)CHECK_MAX_INSTANCES * 2 + 64 && !c->oom; round++) {
        bool progress = k->field_progress;
        k->field_progress = false;
        for (size_t i = c->instances.len; i-- > 0 && !c->oom;) {
            fn_instance_t *inst = c->instances.items[i];
            if (!inst->saw_unknown) {
                continue;
            }
            type_id_t before = inst->return_type;
            size_t count = c->instances.len;
            run_passes(k, inst);
            if ((before == TYPE_UNKNOWN && inst->return_type != TYPE_UNKNOWN) ||
                c->instances.len != count || k->field_progress) {
                progress = true;
            }
        }
        if (progress || c->oom) {
            continue;
        }
        bool has_unknown = false;
        bool settled_quiet = false;
        for (size_t s = 0; s < c->names.shapes.len && !c->oom; s++) {
            const shape_info_t *shape = &c->names.shapes.items[s];
            for (uint32_t f = 0; f < shape->nfields; f++) {
                if (c->shape_field_types[s][f] != TYPE_UNKNOWN) {
                    continue;
                }
                has_unknown = true;
                if (k->field_saw_literal[s][f]) {
                    c->shape_field_types[s][f] = TYPE_I64;
                    settled_quiet = true;
                }
            }
        }
        for (size_t i = 0; i < c->instances.len && !c->oom; i++) {
            fn_instance_t *inst = c->instances.items[i];
            if (inst->return_type != TYPE_UNKNOWN) {
                continue;
            }
            has_unknown = true;
            if (inst->returned_literal) {
                inst->return_type = TYPE_I64;
                inst->saw_unknown = true;
                settled_quiet = true;
            } else if (inst->returned_error) {
                fail_return(k, inst);
                inst->saw_unknown = true;
                settled_quiet = true;
            }
        }
        if (!has_unknown || c->oom) {
            return;
        }
        if (settled_quiet) {
            continue;
        }
        bool reported_field = false;
        for (size_t s = 0; s < c->names.shapes.len && !c->oom; s++) {
            const shape_info_t *shape = &c->names.shapes.items[s];
            for (size_t m = 0; m < shape->members.len && !c->oom; m++) {
                const shape_member_t *mem = &shape->members.items[m];
                if (mem->kind != MEMBER_FIELD ||
                    c->shape_field_types[s][mem->field_index] != TYPE_UNKNOWN) {
                    continue;
                }
                REPORT_PERSIST(k, nullptr, mem->decl,
                               "cannot infer the type of field '%.*s' of shape '%.*s'",
                               STR_ARG(mem->name), STR_ARG(shape->name));
                c->shape_field_types[s][mem->field_index] = TYPE_ERROR;
                reported_field = true;
            }
        }
        bool reported_fn = false;
        for (size_t i = 1; i < c->instances.len && !c->oom; i++) {
            fn_instance_t *inst = c->instances.items[i];
            if (inst->return_type != TYPE_UNKNOWN) {
                continue;
            }
            const char *who = fn_label(k, inst);
            REPORT_PERSIST(k, inst, inst_info(k, inst)->node,
                           "cannot infer the return type of %s: every '^' depends on its own result",
                           who);
            fail_return(k, inst);
            inst->saw_unknown = true;
            reported_fn = true;
        }
        if (!reported_field && !reported_fn && !c->oom &&
            c->instances.items[0]->return_type == TYPE_UNKNOWN) {
            fn_instance_t *main_inst = c->instances.items[0];
            REPORT_PERSIST(k, main_inst, 0,
                           "cannot infer the return type of the script: every '^' depends on its own result");
            fail_return(k, main_inst);
            main_inst->saw_unknown = true;
        }
    }
}

/*
 * The name and argument types of `inst` for a note, `add(i64, f64)`, in
 * the check arena; "this function" stands in for a missing name. NULL on
 * OOM.
 */
static char *inst_signature(checker_t *k, const fn_instance_t *inst) {
    const fn_info_t *info = inst_info(k, inst);
    char unnamed[32];
    const char *name = info->name.ptr;
    size_t name_len = info->name.len;
    if (name_len == 0) {
        int wrote = snprintf(unnamed, sizeof unnamed, "<fn#%" PRIu32 ">", info->node);
        name = unnamed;
        name_len = wrote > 0 ? (size_t)wrote : 0;
    }
    char buf[32];
    size_t len = name_len + 2;
    for (uint32_t i = 0; i < inst->key.nargs; i++) {
        len += strlen(tname(k, inst->key.args[i], buf)) + (i > 0 ? 2 : 0);
    }
    char *out = arena_alloc(k->c->arena, len + 1);
    if (out == nullptr) {
        return nullptr;
    }
    size_t at = name_len;
    memcpy(out, name, name_len);
    out[at++] = '(';
    for (uint32_t i = 0; i < inst->key.nargs; i++) {
        if (i > 0) {
            out[at++] = ',';
            out[at++] = ' ';
        }
        const char *type = tname(k, inst->key.args[i], buf);
        size_t type_len = strlen(type);
        memcpy(out + at, type, type_len);
        at += type_len;
    }
    out[at++] = ')';
    out[at] = '\0';
    return out;
}

/* The instance that created `inst`, or NULL for `<main>`. */
static const fn_instance_t *caller_of(const checker_t *k, const fn_instance_t *inst) {
    return inst->caller == INSTANCE_NONE ? nullptr : k->c->instances.items[inst->caller];
}

/*
 * Appends to check_t.notes the note under entry `diag` of the caller's
 * list for the call that created `at`: "in add(i64, f64), called here",
 * and with `skipped` > 0 how many calls of the chain it leaves out.
 */
static void add_note(checker_t *k, const fn_instance_t *at, size_t diag, uint32_t skipped) {
    char *signature = inst_signature(k, at);
    diag_array_t one = {0};
    bool ok = signature != nullptr &&
              (skipped == 0
                   ? types_report(k->c->arena, &one, k->c->ast, at->called_at,
                                  "in %s, called here", signature)
                   : types_report(k->c->arena, &one, k->c->ast, at->called_at,
                                  "in %s, called here; %" PRIu32 " call%s in between %s not shown",
                                  signature, skipped, skipped == 1 ? "" : "s",
                                  skipped == 1 ? "is" : "are"));
    if (!ok || !array_push(k->c->arena, &k->c->notes,
                           ((check_note_t){.diag = diag, .note = one.items[0]}))) {
        set_oom(k);
    }
}

/*
 * Appends the notes under entry `diag` of the caller's list, a diagnostic
 * of `inst`: one per call on the chain that created `inst`, innermost
 * first, at most CHECK_MAX_NOTES (see "Notes" in types/check.h). None for
 * `<main>` or NULL. The chain is walked only as far as it is shown, and
 * its outermost call is found through fn_instance_t.outer.
 */
static void add_notes(checker_t *k, const fn_instance_t *inst, size_t diag) {
    if (inst == nullptr || is_main(inst)) {
        return;
    }
    uint32_t shown = inst->chain <= CHECK_MAX_NOTES ? inst->chain : CHECK_MAX_NOTES - 1;
    const fn_instance_t *at = inst;
    for (uint32_t i = 0; i < shown && at != nullptr && !k->c->oom; i++) {
        add_note(k, at, diag, 0);
        at = caller_of(k, at);
    }
    if (shown < inst->chain && !k->c->oom) {
        add_note(k, k->c->instances.items[inst->outer], diag, inst->chain - shown - 1);
    }
}

/*
 * Appends `list` to `out`, skipping a diagnostic whose offset and message
 * were already appended. A function specialized twice can report the same
 * type error from both instances; it is shown once, with the notes of the
 * instance it came from first. Each appended diagnostic's notes name the
 * instance `from_each` gives for it (an instance id per entry of `list`),
 * or else `from`.
 */
static void merge_diags(checker_t *k, map_t *seen, const diag_array_t *list,
                        const instance_id_array_t *from_each, const fn_instance_t *from,
                        diag_array_t *out) {
    for (size_t i = 0; i < list->len && !k->c->oom; i++) {
        const diag_t *diag = &list->items[i];
        size_t len = strlen(diag->message);
        size_t key_len = sizeof diag->offset + len;
        char small[256];
        char *key = key_len <= sizeof small ? small : arena_alloc(k->c->arena, key_len);
        if (key == nullptr) {
            set_oom(k);
            return;
        }
        memcpy(key, &diag->offset, sizeof diag->offset);
        memcpy(key + sizeof diag->offset, diag->message, len);
        str_t slice = {.ptr = key, .len = key_len};
        if (map_has(seen, slice)) {
            continue;
        }
        if (!map_put(seen, slice, nullptr) || !array_push(k->c->arena, out, *diag)) {
            set_oom(k);
            return;
        }
        const fn_instance_t *origin = from;
        if (from_each != nullptr && i < from_each->len && from_each->items[i] != INSTANCE_NONE) {
            origin = k->c->instances.items[from_each->items[i]];
        }
        add_notes(k, origin, out->len - 1);
    }
}

check_t check_file(arena_t *arena, const ast_t *ast, diag_array_t *diags) {
    check_t c = {.ast = ast, .arena = arena};
    if (arena == nullptr || ast == nullptr || ast->oom || ast->nodes.len == 0) {
        c.oom = true;
        return c;
    }
    map_init(&c.index, arena);
    if (!type_table_init(&c.types, arena)) {
        c.oom = true;
        return c;
    }
    c.names = resolve_file(arena, ast, diags);
    if (c.names.oom) {
        c.oom = true;
        return c;
    }
    if (c.names.shapes.len > 0) {
        type_table_set_shape_names(&c.types, c.names.shape_names, (uint32_t)c.names.shapes.len);
    }
    c.has_errors = c.names.has_errors;

    checker_t k = {.c = &c};
    str_t key = {0};
    if (!build_key(&k, 0, nullptr, 0, &key)) {
        c.oom = true;
        return c;
    }
    k.main = new_instance(&k, 0, nullptr, 0, key);
    if (k.main == nullptr) {
        return c;
    }
    if (!init_shape_fields(&k)) {
        return c;
    }
    k.inst = k.main;
    check_new_instance(&k, k.main, 0);
    resolve_unknown_returns(&k);
    check_shape_cycles(&k);

    if (diags != nullptr && !c.oom) {
        map_t seen;
        map_init(&seen, arena);
        merge_diags(&k, &seen, &k.persist, &k.persist_from, nullptr, diags);
        for (size_t i = 0; i < c.instances.len && !c.oom; i++) {
            const fn_instance_t *inst = c.instances.items[i];
            merge_diags(&k, &seen, &inst->kept, nullptr, inst, diags);
            merge_diags(&k, &seen, &inst->diags, nullptr, inst, diags);
        }
    }
    return c;
}

const fn_instance_t *check_instance(const check_t *check, instance_id_t id) {
    if (check == nullptr || check->oom || id == INSTANCE_NONE || id >= check->instances.len) {
        return nullptr;
    }
    return check->instances.items[id];
}

instance_id_t check_find_instance(const check_t *check, inst_key_t key) {
    if (check == nullptr || check->oom || (key.nargs > 0 && key.args == nullptr)) {
        return INSTANCE_NONE;
    }
    if (key.nargs <= 8) {
        uint32_t buf[9];
        buf[0] = key.fn.node;
        for (uint32_t i = 0; i < key.nargs; i++) {
            buf[1 + i] = key.args[i];
        }
        str_t slice = {.ptr = (const char *)buf, .len = (1 + (size_t)key.nargs) * sizeof(uint32_t)};
        void *found = nullptr;
        if (map_lookup(&check->index, slice, &found)) {
            return ((const fn_instance_t *)found)->id;
        }
        return INSTANCE_NONE;
    }
    for (size_t i = 0; i < check->instances.len; i++) {
        const fn_instance_t *inst = check->instances.items[i];
        if (inst->key.fn.node != key.fn.node || inst->key.nargs != key.nargs) {
            continue;
        }
        if (memcmp(inst->key.args, key.args, (size_t)key.nargs * sizeof *key.args) == 0) {
            return inst->id;
        }
    }
    return INSTANCE_NONE;
}

type_id_t check_type_of(const check_t *check, instance_id_t id, node_id_t node) {
    const fn_instance_t *inst = check_instance(check, id);
    if (inst == nullptr || node < inst->lo || node - inst->lo >= inst->count) {
        return TYPE_NONE;
    }
    return inst->types[node - inst->lo];
}

symbol_id_t check_symbol_of(const check_t *check, instance_id_t id, node_id_t node) {
    if (check_type_of(check, id, node) == TYPE_NONE) {
        return SYMBOL_NONE;
    }
    const ast_node_t *n = ast_get(check->ast, node);
    if (n == nullptr || (n->kind != AST_IDENT && n->kind != AST_BIND_ITEM)) {
        return SYMBOL_NONE;
    }
    return check->names.symbol_of[node];
}

instance_id_t check_call_target(const check_t *check, instance_id_t id, node_id_t node) {
    const fn_instance_t *inst = check_instance(check, id);
    if (inst == nullptr || node < inst->lo || node - inst->lo >= inst->count) {
        return INSTANCE_NONE;
    }
    return inst->targets[node - inst->lo];
}

type_id_t check_field_type(const check_t *check, shape_id_t sid, uint32_t field_index) {
    if (check == nullptr || check->oom || check->shape_field_types == nullptr ||
        sid == SHAPE_NONE || (size_t)sid >= check->names.shapes.len) {
        return TYPE_NONE;
    }
    const shape_info_t *shape = &check->names.shapes.items[sid];
    if (field_index >= shape->nfields) {
        return TYPE_NONE;
    }
    return check->shape_field_types[sid][field_index];
}

local_slot_t check_slot_of(const check_t *check, instance_id_t id, node_id_t node) {
    symbol_id_t symbol = check_symbol_of(check, id, node);
    if (symbol == SYMBOL_NONE) {
        return LOCAL_SLOT_NONE;
    }
    const symbol_t *sym = &check->names.symbols.items[symbol];
    const ast_node_t *n = ast_get(check->ast, node);
    /* An identifier is a binding only when it is the parameter itself. */
    if (n->kind == AST_IDENT && sym->decl != node) {
        return LOCAL_SLOT_NONE;
    }
    return sym->slot;
}

/* Prints ` sym <id> <name>` and, when `slot`, ` slot <scope>:<index>`. */
static void print_symbol(FILE *out, const check_t *check, symbol_id_t symbol, bool slot) {
    const symbol_t *sym = &check->names.symbols.items[symbol];
    fprintf(out, " sym %" PRIu32 " %.*s", symbol, STR_ARG(sym->name));
    if (slot) {
        fprintf(out, " slot %" PRIu32 ":%" PRIu32, sym->slot.scope, sym->slot.index);
    }
}

/* Prints the header line of `inst`. */
static void print_header(FILE *out, const check_t *check, const fn_instance_t *inst) {
    const fn_info_t *info = &check->names.fns.items[inst->fn_info];
    char buf[32];
    fprintf(out, "instance %" PRIu32 " ", inst->id);
    if (inst->key.fn.node == 0) {
        fputs("<main>", out);
    } else if (info->name.len > 0) {
        fprintf(out, "%.*s", STR_ARG(info->name));
    } else {
        fprintf(out, "<fn#%" PRIu32 ">", info->node);
    }
    fputc('(', out);
    for (uint32_t i = 0; i < inst->key.nargs; i++) {
        fprintf(out, "%s%s", i > 0 ? ", " : "",
                type_name(&check->types, inst->key.args[i], buf, sizeof buf));
    }
    fprintf(out, ") -> %s\n", type_name(&check->types, inst->return_type, buf, sizeof buf));
}

bool check_print(const check_t *check, FILE *out) {
    if (check == nullptr || out == nullptr || check->oom) {
        return false;
    }
    char buf[32];
    for (size_t s = 0; s < check->names.shapes.len; s++) {
        const shape_info_t *shape = &check->names.shapes.items[s];
        fprintf(out, "shape %.*s\n", STR_ARG(shape->name));
        for (size_t m = 0; m < shape->members.len; m++) {
            const shape_member_t *mem = &shape->members.items[m];
            if (mem->kind == MEMBER_FIELD) {
                type_id_t ft = check_field_type(check, (shape_id_t)s, mem->field_index);
                fprintf(out, "  %s field %.*s: %s%s\n", bind_kind_name(mem->bind_kind),
                        STR_ARG(mem->name), type_name(&check->types, ft, buf, sizeof buf),
                        mem->has_default ? " (default)" : "");
            } else {
                fprintf(out, "  %s method %.*s\n", bind_kind_name(mem->bind_kind),
                        STR_ARG(mem->name));
            }
        }
    }
    for (size_t i = 0; i < check->instances.len; i++) {
        const fn_instance_t *inst = check->instances.items[i];
        print_header(out, check, inst);
        for (uint32_t j = 0; j < inst->count; j++) {
            if (inst->types[j] == TYPE_NONE) {
                continue;
            }
            node_id_t id = inst->lo + j;
            const ast_node_t *node = ast_get(check->ast, id);
            fprintf(out, "  #%" PRIu32 " %s: %s", id, ast_kind_name(node->kind),
                    type_name(&check->types, inst->types[j], buf, sizeof buf));
            symbol_id_t symbol = check->names.symbol_of[id];
            if (node->kind == AST_CALL && inst->targets[j] != INSTANCE_NONE) {
                fprintf(out, " -> instance %" PRIu32, inst->targets[j]);
            } else if (node->kind == AST_BIND_ITEM && symbol != SYMBOL_NONE) {
                const symbol_t *sym = &check->names.symbols.items[symbol];
                bool assign = (check->names.flags[id] & RESOLVE_F_ASSIGN) != 0;
                fprintf(out, " %s", assign ? "assign" : bind_kind_name(sym->kind));
                print_symbol(out, check, symbol, true);
            } else if (node->kind == AST_IDENT && symbol != SYMBOL_NONE) {
                const symbol_t *sym = &check->names.symbols.items[symbol];
                bool param = sym->decl == id;
                if (param) {
                    fputs(" param", out);
                }
                print_symbol(out, check, symbol, param);
            }
            fputc('\n', out);
        }
    }
    return !ferror(out);
}
