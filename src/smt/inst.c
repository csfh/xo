/*
 * smt/inst.c - What each instruction means.
 *
 * Integer arithmetic wraps as the compiled code does, and division
 * truncates toward zero. A list index out of bounds, a division by zero and
 * a signed division that overflows (INT_MIN / -1, % too) trap at run time,
 * so they are obligations.
 */

#include "smt/internal.h"

#include <inttypes.h>
#include <string.h>

static const char *const MAX_LEN = "4611686018427387904";

const char *smt_line(const smt_enc_t *e, node_id_t node) {
    return e->prog->source_line(e->prog->source_ctx, node);
}

static const char *either(const char *a, const char *b) {
    return a != nullptr ? a : b;
}

static smt_sym_t value(const smt_frame_t *f, ir_val_t v) {
    if (v < f->fn->nvalues && f->vals[v].term != nullptr) {
        return f->vals[v];
    }
    return (smt_sym_t){.term = "true"};
}

/* The result of `in` is `term`, under a name of its own. */
static void define(smt_frame_t *f, const ir_inst_t *in, const char *term, const char *doubt) {
    f->vals[in->result] = (smt_sym_t){
        .term = smt_define(f->e, smt_sort(f->e, in->type), term),
        .doubt = doubt,
    };
}

/* The result of `in` is anything its type allows, because of `why`. */
static void opaque(smt_frame_t *f, const ir_inst_t *in, const char *why) {
    const char *term = smt_declare(f->e, in->type);
    const char *lossy = smt_facts(f->e, &f->st, term, in->type, SMT_FACT_INVARIANTS, f->pc);
    f->st.doubt = either(f->st.doubt, lossy);
    f->vals[in->result] = (smt_sym_t){.term = term, .doubt = why};
}

/* `goal` must hold here, or the program traps: `what` holds, else `broken`. */
static void safety(smt_frame_t *f, const ir_inst_t *in, smt_site_kind_t site_kind,
                   const char *what, const char *broken, const char *goal,
                   const char *doubt) {
    switch (f->mode) {
    case SMT_WALK_CHECK:
    case SMT_WALK_OBLIGE: {
        const char *at = smt_line(f->e, in->node);
        smt_oblige(f, site_kind, UINT32_MAX, smt_fmt(f->e->arena, "%s: %s", at, what),
                   smt_fmt(f->e->arena, "%s: %s", at, broken), nullptr, goal, doubt, nullptr);
        break;
    }
    case SMT_WALK_ASSUME:
        smt_assume(f->e, f->pc, goal);
        break;
    case SMT_WALK_PURE:
        break;
    }
}

/* `x`, one step outside `type`'s range at most, brought back into it. */
static const char *wrap_once(smt_enc_t *e, type_id_t type, const char *x) {
    const char *lo;
    const char *hi;
    const char *span;
    smt_int_bounds(type, &lo, &hi, &span);
    const char *t = smt_define(e, "Int", x);
    return smt_fmt(e->arena, "(ite (> %s %s) (- %s %s) (ite (< %s %s) (+ %s %s) %s))", t, hi,
                   t, span, t, lo, t, span, t);
}

/* Any integer reduced into `type`'s range. */
static const char *wrap_any(smt_enc_t *e, type_id_t type, const char *x) {
    const char *lo;
    const char *hi;
    const char *span;
    smt_int_bounds(type, &lo, &hi, &span);
    if (!type_is_signed_int(type)) {
        return smt_fmt(e->arena, "(mod %s %s)", x, span);
    }
    /* -lo is the half span. */
    return smt_fmt(e->arena, "(+ (mod (- %s %s) %s) %s)", x, lo, span, lo);
}

static void exec_divide(smt_frame_t *f, const ir_inst_t *in, smt_sym_t x, smt_sym_t y) {
    smt_enc_t *e = f->e;
    type_id_t type = in->aux_type;
    const char *doubt = either(x.doubt, y.doubt);
    bool rem = in->tok_op == TOK_PERCENT;
    safety(f, in, SMT_SITE_DIV_ZERO, "divisor is not zero", "division by zero",
           smt_fmt(e->arena, "(distinct %s 0)", y.term), y.doubt);
    if (!type_is_signed_int(type)) {
        define(f, in, smt_fmt(e->arena, "(%s %s %s)", rem ? "mod" : "div", x.term, y.term),
               doubt);
        return;
    }
    const char *lo;
    const char *hi;
    const char *span;
    smt_int_bounds(type, &lo, &hi, &span);
    safety(f, in, SMT_SITE_DIV_OVERFLOW, "division does not overflow",
           "signed division overflow",
           smt_fmt(e->arena, "(not (and (= %s %s) (= %s (- 1))))", x.term, lo, y.term), doubt);
    /* SMT `div` rounds so the remainder is positive; truncation mirrors it. */
    const char *term =
        rem ? smt_fmt(e->arena, "(ite (>= %s 0) (mod %s %s) (- (mod (- %s) %s)))", x.term,
                      x.term, y.term, x.term, y.term)
            : smt_fmt(e->arena, "(ite (>= %s 0) (div %s %s) (- (div (- %s) %s)))", x.term,
                      x.term, y.term, x.term, y.term);
    define(f, in, term, doubt);
}

static void exec_shift(smt_frame_t *f, const ir_inst_t *in, smt_sym_t x) {
    smt_enc_t *e = f->e;
    const ir_fn_t *fn = f->fn;
    type_id_t type = in->aux_type;
    uint32_t width = 8u << ((type - TYPE_I8) % 4);
    for (size_t i = 0; i < fn->insts.len; i++) {
        const ir_inst_t *def = &fn->insts.items[i];
        if (def->result != in->binop.rhs) {
            continue;
        }
        if (def->op != IR_CONST_INT) {
            break;
        }
        uint32_t by = (uint32_t)(def->ival & (width - 1));
        const char *power = smt_fmt(e->arena, "%" PRIu64, UINT64_C(1) << by);
        if (in->tok_op == TOK_LT_LT) {
            const char *wide = smt_fmt(e->arena, "(* %s %s)", x.term, power);
            define(f, in, wrap_any(e, type, wide), x.doubt);
        } else {
            define(f, in, smt_fmt(e->arena, "(div %s %s)", x.term, power), x.doubt);
        }
        return;
    }
    opaque(f, in, "depends on a shift by a variable");
}

static void exec_binop(smt_frame_t *f, const ir_inst_t *in) {
    smt_enc_t *e = f->e;
    type_id_t type = in->aux_type;
    smt_sym_t x = value(f, in->binop.lhs);
    smt_sym_t y = value(f, in->binop.rhs);
    const char *doubt = either(x.doubt, y.doubt);
    token_kind_t op = in->tok_op;
    bool eq = op == TOK_EQ_EQ || op == TOK_EQ_EQ_EQ;
    bool ne = op == TOK_BANG_EQ || op == TOK_BANG_EQ_EQ;
    if (type_is_float(type)) {
        opaque(f, in, "depends on a float value");
        return;
    }
    if (eq || ne) {
        /* NaN is not equal to itself, wherever it is kept. */
        if (smt_type_has_float(e->prog->mod, type)) {
            opaque(f, in, "depends on comparing floats");
            return;
        }
        if (smt_type_has_heap(e->prog->mod, type)) {
            /* Lists and maps compare by content: one container is equal to itself. */
            const char *same = smt_declare(e, TYPE_BOOL);
            smt_assume(e, f->pc,
                       smt_fmt(e->arena, "(=> (= %s %s) %s)", x.term, y.term, same));
            const char *cwhy = smt_type_has_map(e->prog->mod, type)
                                   ? "depends on comparing maps by content"
                                   : "depends on comparing lists by content";
            define(f, in, ne ? smt_fmt(e->arena, "(not %s)", same) : same, cwhy);
            return;
        }
        define(f, in,
               smt_fmt(e->arena, "(%s %s %s)", ne ? "distinct" : "=", x.term, y.term), doubt);
        return;
    }
    if (type_is_str_like(type)) {
        const char *term = nullptr;
        switch (op) {
        case TOK_LT:
            term = smt_fmt(e->arena, "(str.< %s %s)", x.term, y.term);
            break;
        case TOK_LT_EQ:
            term = smt_fmt(e->arena, "(str.<= %s %s)", x.term, y.term);
            break;
        case TOK_GT:
            term = smt_fmt(e->arena, "(str.< %s %s)", y.term, x.term);
            break;
        case TOK_GT_EQ:
            term = smt_fmt(e->arena, "(str.<= %s %s)", y.term, x.term);
            break;
        default:
            opaque(f, in, "depends on a string operator");
            return;
        }
        define(f, in, term, doubt);
        return;
    }
    const char *sym = nullptr;
    switch (op) {
    case TOK_LT:
        sym = "<";
        break;
    case TOK_LT_EQ:
        sym = "<=";
        break;
    case TOK_GT:
        sym = ">";
        break;
    case TOK_GT_EQ:
        sym = ">=";
        break;
    case TOK_PLUS:
    case TOK_MINUS: {
        const char *raw = smt_fmt(e->arena, "(%s %s %s)", op == TOK_PLUS ? "+" : "-", x.term,
                                  y.term);
        define(f, in, wrap_once(e, type, raw), doubt);
        return;
    }
    case TOK_STAR: {
        const char *raw = smt_fmt(e->arena, "(* %s %s)", x.term, y.term);
        define(f, in, wrap_any(e, type, raw), doubt);
        return;
    }
    case TOK_SLASH:
    case TOK_PERCENT:
        exec_divide(f, in, x, y);
        return;
    case TOK_LT_LT:
    case TOK_GT_GT:
        exec_shift(f, in, x);
        return;
    default:
        opaque(f, in, "depends on a bitwise operator");
        return;
    }
    define(f, in, smt_fmt(e->arena, "(%s %s %s)", sym, x.term, y.term), doubt);
}

static void exec_unop(smt_frame_t *f, const ir_inst_t *in) {
    smt_enc_t *e = f->e;
    type_id_t type = in->type;
    smt_sym_t x = value(f, in->unop.operand);
    if (type_is_float(type)) {
        opaque(f, in, "depends on a float value");
    } else if (in->tok_op == TOK_BANG) {
        define(f, in, smt_fmt(e->arena, "(not %s)", x.term), x.doubt);
    } else if (in->tok_op == TOK_MINUS) {
        define(f, in, wrap_once(e, type, smt_fmt(e->arena, "(- %s)", x.term)), x.doubt);
    } else if (type_is_signed_int(type)) {
        define(f, in, smt_fmt(e->arena, "(- (- %s) 1)", x.term), x.doubt);
    } else {
        const char *lo;
        const char *hi;
        const char *span;
        smt_int_bounds(type, &lo, &hi, &span);
        define(f, in, smt_fmt(e->arena, "(- %s %s)", hi, x.term), x.doubt);
    }
}

static void exec_cast(smt_frame_t *f, const ir_inst_t *in) {
    type_id_t from = in->aux_type;
    type_id_t to = in->type;
    smt_sym_t x = value(f, in->unop.operand);
    if (from == to) {
        f->vals[in->result] = x;
        return;
    }
    if (!type_is_int(from) || !type_is_int(to)) {
        opaque(f, in, "depends on a float value");
        return;
    }
    uint32_t from_bits = 8u << ((from - TYPE_I8) % 4);
    uint32_t to_bits = 8u << ((to - TYPE_I8) % 4);
    bool holds = type_is_signed_int(from) == type_is_signed_int(to)
                     ? to_bits >= from_bits
                     : type_is_signed_int(to) && to_bits > from_bits;
    define(f, in, holds ? x.term : wrap_any(f->e, to, x.term), x.doubt);
}

/* The heap index of the list type `list_type`, or UINT32_MAX. */
static uint32_t list_of(const smt_frame_t *f, type_id_t elem) {
    return smt_list_index(f->e->prog, elem);
}

static void exec_list_new(smt_frame_t *f, const ir_inst_t *in) {
    smt_enc_t *e = f->e;
    type_id_t elem = type_list_elem(e->prog->mod->types, in->type);
    uint32_t list = list_of(f, elem);
    /*
     * Each allocation is its own list: a number no parameter's list has
     * (those are not negative) and no other allocation has.
     */
    const char *ref = smt_fmt(e->arena, "(- %" PRIu32 ")", ++e->allocs);
    f->vals[in->result] = (smt_sym_t){.term = ref};
    if (f == e->top) {
        smt_own_t own = {
            .kind = SMT_OWN_ALLOC,
            .inst = (uint32_t)(in - f->fn->insts.items),
            .term = ref,
            .type = in->type,
        };
        if (!array_push(e->arena, &e->own, own)) {
            e->script->oom = true;
        }
    }
    if (list == UINT32_MAX) {
        return;
    }
    const char *data = smt_data_term(e, &f->st, list);
    const char *sort = smt_sort(e, elem);
    const char *items = smt_fmt(e->arena, "(select %s %s)", data, ref);
    const char *doubt = nullptr;
    for (uint32_t i = 0; i < in->list_new.arg_count; i++) {
        smt_sym_t item = value(f, f->fn->args.items[in->list_new.arg_start + i]);
        items = smt_fmt(e->arena, "(store %s %" PRIu32 " %s)", items, i, item.term);
        doubt = either(doubt, item.doubt);
    }
    if (in->list_new.arg_count > 0) {
        f->st.data[list].term =
            smt_define(e, smt_fmt(e->arena, "(Array Int (Array Int %s))", sort),
                       smt_fmt(e->arena, "(store %s %s %s)", data, ref, items));
        smt_taint(e, &f->st.data[list], ref, doubt);
    }
    f->st.len[list].term = smt_define(
        e, "(Array Int Int)",
        smt_fmt(e->arena, "(store %s %s %" PRIu32 ")", smt_len_term(e, &f->st, list), ref,
                in->list_new.arg_count));
}

/* The length of list `ref`, which is never negative. */
static const char *length_of(smt_frame_t *f, uint32_t list, const char *ref) {
    smt_enc_t *e = f->e;
    const char *len = smt_define(
        e, "Int",
        smt_fmt(e->arena, "(select %s %s)", smt_len_term(e, &f->st, list), ref));
    smt_assume(e, f->pc,
               smt_fmt(e->arena, "(and (<= 0 %s) (<= %s %s))", len, len, MAX_LEN));
    return len;
}

/*
 * What a list that existed before the function ran held then also did: said
 * of the heap on entry only, since a later one may hold a new list.
 */
static void entry_element(smt_frame_t *f, const ir_inst_t *in, uint32_t list,
                          const char *ref, const char *index, const char *guard) {
    smt_enc_t *e = f->e;
    if (!smt_type_has_list(e->prog->mod, in->type) || !smt_is_entry(e, ref)) {
        return;
    }
    smt_state_t entry;
    if (!smt_state_init(e, &entry, 0)) {
        return;
    }
    const char *held = smt_fmt(e->arena, "(select (select %s %s) %s)", smt_data0(e, list), ref,
                               index);
    (void)smt_facts(e, &entry, held, in->type, SMT_FACT_PARAM, guard);
    /* Nothing written yet: the element read is that one. */
    const char *name = f->vals[in->result].term;
    if (f->st.data[list].term == nullptr) {
        if (!map_put(&e->entries, (str_t){.ptr = name, .len = strlen(name)}, e)) {
            e->script->oom = true;
        }
        if (f == e->top) {
            smt_own_t own = {.kind = SMT_OWN_PARAM, .term = name, .type = in->type};
            if (!array_push(e->arena, &e->own, own)) {
                e->script->oom = true;
            }
        }
    }
}

static const char *read_length_of(smt_frame_t *f, uint32_t list, const char *ref,
                                  const char **out_doubt) {
    smt_enc_t *e = f->e;
    const char *lw_why = nullptr;
    const char *lw_cond =
        f->mode != SMT_WALK_PURE
            ? smt_live_writer_cond(e, &f->st.len[list], ref, &lw_why)
            : nullptr;
    if (lw_cond != nullptr) {
        const char *n = smt_declare(e, TYPE_I64);
        smt_assume(e, f->pc, smt_fmt(e->arena, "(and (<= 0 %s) (<= %s %s))", n, n, MAX_LEN));
        if (out_doubt != nullptr) {
            *out_doubt = lw_why;
        }
        if (strcmp(lw_cond, "true") == 0) {
            return n;
        }
        const char *base = length_of(f, list, ref);
        return smt_define(e, "Int", smt_fmt(e->arena, "(ite %s %s %s)", lw_cond, n, base));
    }
    if (out_doubt != nullptr) {
        *out_doubt = smt_taint_of(e, &f->st.len[list], ref);
    }
    return length_of(f, list, ref);
}

static void exec_list_get(smt_frame_t *f, const ir_inst_t *in) {
    smt_enc_t *e = f->e;
    smt_sym_t ref = value(f, in->binop.lhs);
    smt_sym_t index = value(f, in->binop.rhs);
    uint32_t list = list_of(f, in->type);
    if (list == UINT32_MAX) {
        opaque(f, in, "depends on an unmodeled list");
        return;
    }
    const char *len_taint = nullptr;
    const char *len = read_length_of(f, list, ref.term, &len_taint);
    const char *inside = smt_fmt(e->arena, "(and (<= 0 %s) (< %s %s))", index.term, index.term,
                                 len);
    const char *len_doubt = either(len_taint, either(ref.doubt, index.doubt));
    safety(f, in, SMT_SITE_BOUNDS, "index is in bounds", "index out of bounds", inside,
           len_doubt);
    const char *guard = smt_and(e, f->pc, inside);
    const char *dw_why = nullptr;
    const char *dw_cond =
        f->mode != SMT_WALK_PURE
            ? smt_live_writer_cond(e, &f->st.data[list], ref.term, &dw_why)
            : nullptr;
    if (dw_cond != nullptr) {
        const char *fresh = smt_declare(e, in->type);
        const char *term =
            strcmp(dw_cond, "true") == 0
                ? fresh
                : smt_define(e, smt_sort(e, in->type),
                             smt_fmt(e->arena, "(ite %s %s (select (select %s %s) %s))",
                                     dw_cond, fresh, smt_data_term(e, &f->st, list), ref.term,
                                     index.term));
        f->vals[in->result] = (smt_sym_t){
            .term = term,
            .doubt = either(dw_why, either(ref.doubt, index.doubt)),
        };
        const char *lossy =
            smt_facts(e, &f->st, term, in->type, SMT_FACT_INVARIANTS, guard);
        f->st.doubt = either(f->st.doubt, lossy);
        return;
    }
    define(f, in,
           smt_fmt(e->arena, "(select (select %s %s) %s)", smt_data_term(e, &f->st, list),
                   ref.term, index.term),
           either(smt_taint_of(e, &f->st.data[list], ref.term),
                  either(ref.doubt, index.doubt)));
    const char *element = f->vals[in->result].term;
    const char *lossy = smt_facts(e, &f->st, element, in->type,
                                  f->mode == SMT_WALK_PURE ? 0 : SMT_FACT_INVARIANTS, guard);
    f->st.doubt = either(f->st.doubt, lossy);
    entry_element(f, in, list, ref.term, index.term, guard);
}

static void exec_list_set(smt_frame_t *f, const ir_inst_t *in) {
    smt_enc_t *e = f->e;
    smt_sym_t ref = value(f, in->list_set.list);
    smt_sym_t index = value(f, in->list_set.index);
    smt_sym_t item = value(f, in->list_set.val);
    uint32_t list = list_of(f, in->aux_type);
    if (list == UINT32_MAX) {
        return;
    }
    const char *len_taint = nullptr;
    const char *len = read_length_of(f, list, ref.term, &len_taint);
    const char *inside = smt_fmt(e->arena, "(and (<= 0 %s) (< %s %s))", index.term, index.term,
                                 len);
    safety(f, in, SMT_SITE_BOUNDS, "index is in bounds", "index out of bounds", inside,
           either(len_taint, either(ref.doubt, index.doubt)));
    const char *data = smt_data_term(e, &f->st, list);
    const char *sort = smt_sort(e, in->aux_type);
    f->st.data[list].term = smt_define(
        e, smt_fmt(e->arena, "(Array Int (Array Int %s))", sort),
        smt_fmt(e->arena, "(store %s %s (store (select %s %s) %s %s))", data, ref.term, data,
                ref.term, index.term, item.term));
    smt_taint(e, &f->st.data[list], ref.term,
              either(item.doubt, either(ref.doubt, index.doubt)));
    const char *dw_why = nullptr;
    const char *dw_cond =
        f->mode != SMT_WALK_PURE
            ? smt_live_writer_cond(e, &f->st.data[list], ref.term, &dw_why)
            : nullptr;
    if (dw_cond != nullptr) {
        smt_forget_arr_ref_if(f, list, false, ref.term, dw_cond, dw_why);
    }
    smt_detach_owner_list(e, &f->st, list, ref.term);
    smt_invalidate_tasks(f, list, ref.term,
                         "depends on a list concurrently written while a task runs");
}

static void exec_list_push(smt_frame_t *f, const ir_inst_t *in) {
    smt_enc_t *e = f->e;
    smt_sym_t ref = value(f, in->binop.lhs);
    smt_sym_t item = value(f, in->binop.rhs);
    uint32_t list = list_of(f, in->aux_type);
    if (list == UINT32_MAX) {
        return;
    }
    const char *len = length_of(f, list, ref.term);
    const char *data = smt_data_term(e, &f->st, list);
    const char *sort = smt_sort(e, in->aux_type);
    f->st.data[list].term = smt_define(
        e, smt_fmt(e->arena, "(Array Int (Array Int %s))", sort),
        smt_fmt(e->arena, "(store %s %s (store (select %s %s) %s %s))", data, ref.term, data,
                ref.term, len, item.term));
    smt_taint(e, &f->st.data[list], ref.term, either(item.doubt, ref.doubt));
    f->st.len[list].term = smt_define(
        e, "(Array Int Int)",
        smt_fmt(e->arena, "(store %s %s (+ %s 1))", smt_len_term(e, &f->st, list), ref.term,
                len));
    smt_taint(e, &f->st.len[list], ref.term, ref.doubt);
    if (f->mode != SMT_WALK_PURE) {
        const char *dw_why = nullptr;
        const char *dw_cond = smt_live_writer_cond(e, &f->st.data[list], ref.term, &dw_why);
        if (dw_cond != nullptr) {
            smt_forget_arr_ref_if(f, list, false, ref.term, dw_cond, dw_why);
        }
        const char *lw_why = nullptr;
        const char *lw_cond = smt_live_writer_cond(e, &f->st.len[list], ref.term, &lw_why);
        if (lw_cond != nullptr) {
            smt_forget_arr_ref_if(f, list, true, ref.term, lw_cond, lw_why);
        }
    }
    smt_invalidate_tasks(f, list, ref.term,
                         "depends on a list concurrently written while a task runs");
}

/* ---- Map operations ---- */

static uint32_t map_of(const smt_frame_t *f, type_id_t map_type) {
    return smt_map_index(f->e->prog, map_type);
}

static const char *map_length_of(smt_frame_t *f, uint32_t mi, const char *ref) {
    smt_enc_t *e = f->e;
    const map_sig_t *ms = type_map_sig(e->prog->mod->types, e->prog->maps[mi]);
    const char *max_b = (ms != nullptr && ms->key == TYPE_BOOL) ? "2" : MAX_LEN;
    const char *len =
        smt_define(e, "Int", smt_fmt(e->arena, "(select %s %s)", smt_mlen_term(e, &f->st, mi), ref));
    smt_assume(e, f->pc, smt_fmt(e->arena, "(and (<= 0 %s) (<= %s %s))", len, len, max_b));
    return len;
}

static const char *read_map_length_of(smt_frame_t *f, uint32_t mi, const char *ref,
                                      const char **out_doubt) {
    smt_enc_t *e = f->e;
    const map_sig_t *ms = type_map_sig(e->prog->mod->types, e->prog->maps[mi]);
    const char *max_b = (ms != nullptr && ms->key == TYPE_BOOL) ? "2" : MAX_LEN;
    const char *lw_why = nullptr;
    const char *lw_cond =
        f->mode != SMT_WALK_PURE ? smt_live_writer_cond(e, &f->st.mlen[mi], ref, &lw_why) : nullptr;
    if (lw_cond != nullptr) {
        const char *n = smt_declare(e, TYPE_I64);
        smt_assume(e, f->pc, smt_fmt(e->arena, "(and (<= 0 %s) (<= %s %s))", n, n, max_b));
        if (out_doubt != nullptr) {
            *out_doubt = lw_why;
        }
        if (strcmp(lw_cond, "true") == 0) {
            return n;
        }
        const char *base = map_length_of(f, mi, ref);
        return smt_define(e, "Int", smt_fmt(e->arena, "(ite %s %s %s)", lw_cond, n, base));
    }
    if (out_doubt != nullptr) {
        *out_doubt = smt_taint_of(e, &f->st.mlen[mi], ref);
    }
    return map_length_of(f, mi, ref);
}

static const char *read_map_has_of(smt_frame_t *f, uint32_t mi, const char *ref, const char *key,
                                   const char **out_doubt) {
    smt_enc_t *e = f->e;
    const char *hw_why = nullptr;
    const char *hw_cond =
        f->mode != SMT_WALK_PURE ? smt_live_writer_cond(e, &f->st.mhas[mi], ref, &hw_why) : nullptr;
    const char *len = map_length_of(f, mi, ref);
    const char *raw =
        smt_define(e, "Bool",
                   smt_fmt(e->arena, "(select (select %s %s) %s)", smt_mhas_term(e, &f->st, mi),
                           ref, key));
    smt_assume(e, f->pc, smt_fmt(e->arena, "(=> (= %s 0) (not %s))", len, raw));
    smt_assume(e, f->pc, smt_fmt(e->arena, "(=> %s (> %s 0))", raw, len));
    if (hw_cond != nullptr) {
        const char *fresh = smt_declare(e, TYPE_BOOL);
        if (out_doubt != nullptr) {
            *out_doubt = hw_why;
        }
        if (strcmp(hw_cond, "true") == 0) {
            return fresh;
        }
        return smt_define(e, "Bool", smt_fmt(e->arena, "(ite %s %s %s)", hw_cond, fresh, raw));
    }
    if (out_doubt != nullptr) {
        *out_doubt = either(smt_taint_of(e, &f->st.mhas[mi], ref),
                            smt_taint_of(e, &f->st.mlen[mi], ref));
    }
    return raw;
}

static const char *read_map_val_of(smt_frame_t *f, uint32_t mi, type_id_t val_ty, const char *ref,
                                   const char *key, const char *has_guard,
                                   const char **out_doubt) {
    smt_enc_t *e = f->e;
    const char *vw_why = nullptr;
    const char *vw_cond =
        f->mode != SMT_WALK_PURE ? smt_live_writer_cond(e, &f->st.mval[mi], ref, &vw_why) : nullptr;
    const char *vsort = smt_sort(e, val_ty);
    const char *guard = smt_and(e, f->pc, has_guard);
    if (vw_cond != nullptr) {
        const char *fresh = smt_declare(e, val_ty);
        const char *term =
            strcmp(vw_cond, "true") == 0
                ? fresh
                : smt_define(e, vsort,
                             smt_fmt(e->arena, "(ite %s %s (select (select %s %s) %s))", vw_cond,
                                     fresh, smt_mval_term(e, &f->st, mi), ref, key));
        if (out_doubt != nullptr) {
            *out_doubt = vw_why;
        }
        const char *lossy = smt_facts(e, &f->st, term, val_ty, SMT_FACT_INVARIANTS, guard);
        f->st.doubt = either(f->st.doubt, lossy);
        return term;
    }
    const char *term =
        smt_define(e, vsort,
                   smt_fmt(e->arena, "(select (select %s %s) %s)", smt_mval_term(e, &f->st, mi),
                           ref, key));
    if (out_doubt != nullptr) {
        *out_doubt = smt_taint_of(e, &f->st.mval[mi], ref);
    }
    const char *lossy = smt_facts(e, &f->st, term, val_ty,
                                  f->mode == SMT_WALK_PURE ? 0 : SMT_FACT_INVARIANTS, guard);
    f->st.doubt = either(f->st.doubt, lossy);
    return term;
}

static void exec_map_new(smt_frame_t *f, const ir_inst_t *in) {
    smt_enc_t *e = f->e;
    uint32_t mi = map_of(f, in->type);
    const char *ref = smt_fmt(e->arena, "(- %" PRIu32 ")", ++e->allocs);
    f->vals[in->result] = (smt_sym_t){.term = ref};
    if (f == e->top) {
        smt_own_t own = {
            .kind = SMT_OWN_ALLOC,
            .inst = (uint32_t)(in - f->fn->insts.items),
            .term = ref,
            .type = in->type,
        };
        if (!array_push(e->arena, &e->own, own)) {
            e->script->oom = true;
        }
    }
    if (mi == UINT32_MAX) {
        return;
    }
    const map_sig_t *ms = type_map_sig(e->prog->mod->types, in->type);
    if (ms == nullptr) {
        return;
    }
    const char *ksort = smt_sort(e, ms->key);
    f->st.mlen[mi].term = smt_define(
        e, "(Array Int Int)",
        smt_fmt(e->arena, "(store %s %s 0)", smt_mlen_term(e, &f->st, mi), ref));
    f->st.mhas[mi].term = smt_define(
        e, smt_fmt(e->arena, "(Array Int (Array %s Bool))", ksort),
        smt_fmt(e->arena, "(store %s %s ((as const (Array %s Bool)) false))",
                smt_mhas_term(e, &f->st, mi), ref, ksort));
}

static void exec_map_put(smt_frame_t *f, const ir_inst_t *in) {
    smt_enc_t *e = f->e;
    smt_sym_t ref = value(f, in->map_op.map);
    smt_sym_t key = value(f, in->map_op.key);
    smt_sym_t val = value(f, in->map_op.val);
    f->vals[in->result] = ref;
    uint32_t mi = map_of(f, in->aux_type);
    if (mi == UINT32_MAX) {
        return;
    }
    const map_sig_t *ms = type_map_sig(e->prog->mod->types, in->aux_type);
    if (ms == nullptr) {
        return;
    }
    const char *has_doubt = nullptr;
    const char *was_in = read_map_has_of(f, mi, ref.term, key.term, &has_doubt);
    const char *len_doubt = nullptr;
    const char *old_len = read_map_length_of(f, mi, ref.term, &len_doubt);
    const char *ksort = smt_sort(e, ms->key);
    const char *vsort = smt_sort(e, ms->val);
    const char *mhas = smt_mhas_term(e, &f->st, mi);
    const char *mval = smt_mval_term(e, &f->st, mi);
    const char *mlen = smt_mlen_term(e, &f->st, mi);

    f->st.mhas[mi].term = smt_define(
        e, smt_fmt(e->arena, "(Array Int (Array %s Bool))", ksort),
        smt_fmt(e->arena, "(store %s %s (store (select %s %s) %s true))", mhas, ref.term, mhas,
                ref.term, key.term));
    f->st.mval[mi].term = smt_define(
        e, smt_fmt(e->arena, "(Array Int (Array %s %s))", ksort, vsort),
        smt_fmt(e->arena, "(store %s %s (store (select %s %s) %s %s))", mval, ref.term, mval,
                ref.term, key.term, val.term));
    f->st.mlen[mi].term = smt_define(
        e, "(Array Int Int)",
        smt_fmt(e->arena, "(store %s %s (ite %s %s (+ %s 1)))", mlen, ref.term, was_in, old_len,
                old_len));

    const char *rk_doubt = either(ref.doubt, key.doubt);
    smt_taint(e, &f->st.mhas[mi], ref.term, rk_doubt);
    smt_taint(e, &f->st.mval[mi], ref.term, either(val.doubt, rk_doubt));
    smt_taint(e, &f->st.mlen[mi], ref.term, either(has_doubt, either(len_doubt, rk_doubt)));

    if (f->mode != SMT_WALK_PURE) {
        const char *lw_why = nullptr;
        const char *lw_cond = smt_live_writer_cond(e, &f->st.mlen[mi], ref.term, &lw_why);
        if (lw_cond != nullptr) {
            smt_forget_map_ref_if(f, mi, ref.term, lw_cond, lw_why);
        }
    }
    smt_invalidate_map_tasks(f, mi, ref.term,
                             "depends on a map concurrently written while a task runs");
}

static void exec_map_get(smt_frame_t *f, const ir_inst_t *in, bool do_remove) {
    smt_enc_t *e = f->e;
    smt_sym_t ref = value(f, in->map_op.map);
    smt_sym_t key = value(f, in->map_op.key);
    uint32_t mi = map_of(f, in->aux_type);
    if (mi == UINT32_MAX) {
        opaque(f, in, "depends on an unmodeled map");
        return;
    }
    const map_sig_t *ms = type_map_sig(e->prog->mod->types, in->aux_type);
    if (ms == nullptr) {
        opaque(f, in, "depends on an unmodeled map");
        return;
    }
    const char *has_doubt = nullptr;
    const char *has_k = read_map_has_of(f, mi, ref.term, key.term, &has_doubt);
    const char *val_doubt = nullptr;
    const char *val_k = read_map_val_of(f, mi, ms->val, ref.term, key.term, has_k, &val_doubt);
    const char *some_cons = smt_variant_cons(e, in->type, 0);
    const char *none_cons = smt_variant_cons(e, in->type, 1);
    const char *rk_doubt = either(ref.doubt, key.doubt);
    define(f, in,
           smt_fmt(e->arena, "(ite %s (%s %s) (%s true))", has_k, some_cons, val_k, none_cons),
           either(has_doubt, either(val_doubt, rk_doubt)));

    if (!do_remove) {
        return;
    }
    const char *len_doubt = nullptr;
    const char *old_len = read_map_length_of(f, mi, ref.term, &len_doubt);
    const char *ksort = smt_sort(e, ms->key);
    const char *mhas = smt_mhas_term(e, &f->st, mi);
    const char *mlen = smt_mlen_term(e, &f->st, mi);
    f->st.mhas[mi].term = smt_define(
        e, smt_fmt(e->arena, "(Array Int (Array %s Bool))", ksort),
        smt_fmt(e->arena, "(store %s %s (store (select %s %s) %s false))", mhas, ref.term, mhas,
                ref.term, key.term));
    f->st.mlen[mi].term = smt_define(
        e, "(Array Int Int)",
        smt_fmt(e->arena, "(store %s %s (ite %s (- %s 1) %s))", mlen, ref.term, has_k, old_len,
                old_len));
    smt_taint(e, &f->st.mhas[mi], ref.term, rk_doubt);
    smt_taint(e, &f->st.mlen[mi], ref.term, either(has_doubt, either(len_doubt, rk_doubt)));

    if (f->mode != SMT_WALK_PURE) {
        const char *lw_why = nullptr;
        const char *lw_cond = smt_live_writer_cond(e, &f->st.mlen[mi], ref.term, &lw_why);
        if (lw_cond != nullptr) {
            smt_forget_map_ref_if(f, mi, ref.term, lw_cond, lw_why);
        }
    }
    smt_invalidate_map_tasks(f, mi, ref.term,
                             "depends on a map concurrently written while a task runs");
}

static void exec_map_seed(smt_frame_t *f, const ir_inst_t *in) {
    smt_enc_t *e = f->e;
    smt_sym_t ref = value(f, in->map_op.map);
    smt_sym_t k0 = value(f, in->map_op.key);
    smt_sym_t k1 = value(f, in->map_op.val);
    uint32_t mi = map_of(f, in->aux_type);
    if (mi == UINT32_MAX) {
        opaque(f, in, "depends on an unmodeled map");
        return;
    }
    const char *len_doubt = nullptr;
    const char *len = read_map_length_of(f, mi, ref.term, &len_doubt);
    const char *ok_cons = smt_variant_cons(e, in->type, 0);
    const char *err_cons = smt_variant_cons(e, in->type, 1);
    const char *err_msg = smt_str_literal(e, "cannot reseed non-empty map", 27);
    define(f, in,
           smt_fmt(e->arena, "(ite (= %s 0) (%s %s) (%s %s))", len, ok_cons, ref.term, err_cons,
                   err_msg),
           either(len_doubt, either(ref.doubt, either(k0.doubt, k1.doubt))));
    if (f->mode != SMT_WALK_PURE) {
        const char *lw_why = nullptr;
        const char *lw_cond = smt_live_writer_cond(e, &f->st.mlen[mi], ref.term, &lw_why);
        if (lw_cond != nullptr) {
            smt_forget_map_ref_if(f, mi, ref.term, lw_cond, lw_why);
        }
    }
    smt_invalidate_map_tasks(f, mi, ref.term,
                             "depends on a map concurrently written while a task runs");
}

static void exec_map_snapshot(smt_frame_t *f, const ir_inst_t *in) {
    smt_enc_t *e = f->e;
    smt_sym_t mref = value(f, in->map_op.map);
    uint32_t mi = map_of(f, in->aux_type);
    type_id_t elem = type_list_elem(e->prog->mod->types, in->type);
    uint32_t list = list_of(f, elem);
    const char *lref = smt_fmt(e->arena, "(- %" PRIu32 ")", ++e->allocs);
    f->vals[in->result] = (smt_sym_t){.term = lref, .doubt = mref.doubt};
    if (f == e->top) {
        smt_own_t own = {
            .kind = SMT_OWN_ALLOC,
            .inst = (uint32_t)(in - f->fn->insts.items),
            .term = lref,
            .type = in->type,
        };
        if (!array_push(e->arena, &e->own, own)) {
            e->script->oom = true;
        }
    }
    if (list == UINT32_MAX || mi == UINT32_MAX) {
        return;
    }
    const char *len_doubt = nullptr;
    const char *mlen = read_map_length_of(f, mi, mref.term, &len_doubt);
    f->st.len[list].term = smt_define(
        e, "(Array Int Int)",
        smt_fmt(e->arena, "(store %s %s %s)", smt_len_term(e, &f->st, list), lref, mlen));
    smt_taint(e, &f->st.len[list], lref, either(len_doubt, mref.doubt));
    smt_taint(e, &f->st.data[list], lref, "depends on map snapshot elements");
}

/* `value` (a `type`) with the field at `path` replaced by `item`. */
static const char *update(smt_enc_t *e, const char *value, type_id_t type,
                          const uint32_t *path, uint32_t len, const char *item) {
    if (len == 0) {
        return item;
    }
    shape_id_t sid = type_shape_id(e->prog->mod->types, type);
    const shape_info_t *shape = &e->prog->mod->shapes->items[sid];
    smt_sb_t sb = {.arena = e->arena};
    smt_sb_printf(&sb, "(%s", smt_shape_cons(e, sid));
    for (uint32_t f = 0; f < shape->nfields; f++) {
        const char *old = smt_fmt(e->arena, "(%s %s)", smt_field_name(e, sid, f), value);
        if (f == path[0]) {
            old = update(e, old, ir_field_type(e->prog->mod, sid, f), path + 1, len - 1, item);
        }
        smt_sb_printf(&sb, " %s", old);
    }
    smt_sb_add(&sb, ")");
    return sb.oom ? value : sb.data;
}

/* A datatype value of `count` arguments from `f->fn->args`. */
static void exec_construct(smt_frame_t *f, const ir_inst_t *in, const char *cons,
                           uint32_t start, uint32_t count) {
    smt_enc_t *e = f->e;
    smt_sb_t sb = {.arena = e->arena};
    const char *doubt = nullptr;
    smt_sb_add(&sb, cons);
    for (uint32_t i = 0; i < count; i++) {
        smt_sym_t item = value(f, f->fn->args.items[start + i]);
        smt_sb_printf(&sb, " %s", item.term);
        doubt = either(doubt, item.doubt);
    }
    define(f, in, count > 0 ? smt_fmt(e->arena, "(%s)", sb.data) : sb.data, doubt);
}

static void exec_str_build(smt_frame_t *f, const ir_inst_t *in) {
    smt_enc_t *e = f->e;
    const ir_module_t *mod = e->prog->mod;
    smt_sb_t sb = {.arena = e->arena};
    const char *doubt = nullptr;
    uint32_t n = in->str_build.part_count;
    for (uint32_t i = 0; i < n; i++) {
        ir_str_part_t part = f->fn->str_parts.items[in->str_build.part_start + i];
        if (!part.is_hole) {
            ir_str_t s = mod->strings.items[part.str_id];
            smt_sb_printf(&sb, " %s", smt_str_literal(e, s.ptr, (size_t)s.len));
        } else if (part.type == TYPE_STR || part.type == TYPE_BOOL || type_is_int(part.type)) {
            smt_sym_t item = value(f, part.val);
            const char *x = item.term;
            if (part.type == TYPE_BOOL) {
                x = smt_fmt(e->arena, "(ite %s \"|\" \"_\")", x);
            } else if (part.type != TYPE_STR) {
                /* `str.from_int` has no negative numbers. */
                x = smt_fmt(e->arena,
                            "(ite (< %s 0) (str.++ \"-\" (str.from_int (- %s))) (str.from_int %s))",
                            x, x, x);
            }
            smt_sb_printf(&sb, " %s", x);
            doubt = either(doubt, item.doubt);
        } else {
            opaque(f, in, "depends on an interpolated value");
            return;
        }
    }
    if (n == 0) {
        define(f, in, "\"\"", doubt);
    } else if (n == 1) {
        define(f, in, sb.data + 1, doubt);
    } else {
        define(f, in, smt_fmt(e->arena, "(str.++%s)", sb.data), doubt);
    }
}

static void exec_check(smt_frame_t *f, const ir_inst_t *in) {
    smt_enc_t *e = f->e;
    const ir_module_t *mod = e->prog->mod;
    const ir_clause_t *c = &mod->clauses.items[in->check.clause];
    smt_sym_t cond = value(f, in->check.operand);
    if (f->mode == SMT_WALK_PURE) {
        /* Nothing is assumed here, so what rests on this check is not told. */
        f->st.doubt = either(f->st.doubt, "depends on an invariant checked inside a clause");
        return;
    }
    /*
     * A callee verified on its own is assumed to have passed its checks, and
     * a precondition is what the code is given. An invariant's code is run
     * only as part of this function, so what it checks is proven here.
     */
    if (f->mode == SMT_WALK_ASSUME || c->kind == IR_CLAUSE_REQUIRES) {
        smt_assume(e, f->pc, cond.term);
        f->st.doubt = either(f->st.doubt, cond.doubt);
        return;
    }
    const char *note = nullptr;
    if (c->kind == IR_CLAUSE_LOOP) {
        note = "on entry to the loop";
        for (uint32_t li = 0; li < f->fn->loops.len; li++) {
            const ir_loop_t *loop = &f->fn->loops.items[li];
            for (size_t i = 0; i < loop->invariants.len; i++) {
                if (loop->invariants.items[i] == in->check.clause && smt_in_loop(f, li)) {
                    note = "after an iteration";
                }
            }
        }
    } else if (in->node != c->node) {
        note = smt_fmt(e->arena, "at %s", smt_line(e, in->node));
    }
    smt_oblige_clause(f, SMT_SITE_CHECK, in->check.clause, note, cond.term, cond.doubt);
}

void smt_exec(smt_frame_t *f, const ir_inst_t *in) {
    smt_enc_t *e = f->e;
    const ir_module_t *mod = e->prog->mod;
    const ir_fn_t *fn = f->fn;
    switch (in->op) {
    case IR_CONST_INT:
        f->vals[in->result] = (smt_sym_t){.term = smt_int_literal(e, in->type, in->ival)};
        break;
    case IR_CONST_FLOAT:
        opaque(f, in, "depends on a float value");
        break;
    case IR_CONST_BOOL:
        f->vals[in->result] = (smt_sym_t){.term = in->bval ? "true" : "false"};
        break;
    case IR_CONST_STR: {
        ir_str_t s = mod->strings.items[in->str_id];
        f->vals[in->result] =
            (smt_sym_t){.term = smt_str_literal(e, s.ptr, (size_t)s.len)};
        break;
    }
    case IR_CONST_UNIT:
        f->vals[in->result] = (smt_sym_t){.term = "true"};
        break;
    case IR_MAP_NEW:
        exec_map_new(f, in);
        break;
    case IR_MAP_PUT:
        exec_map_put(f, in);
        break;
    case IR_MAP_GET:
        exec_map_get(f, in, false);
        break;
    case IR_MAP_REMOVE:
        exec_map_get(f, in, true);
        break;
    case IR_MAP_HAS: {
        smt_sym_t ref = value(f, in->map_op.map);
        smt_sym_t key = value(f, in->map_op.key);
        uint32_t mi = map_of(f, in->aux_type);
        if (mi == UINT32_MAX) {
            opaque(f, in, "depends on an unmodeled map");
            break;
        }
        const char *has_doubt = nullptr;
        const char *has_k = read_map_has_of(f, mi, ref.term, key.term, &has_doubt);
        f->vals[in->result] = (smt_sym_t){
            .term = has_k,
            .doubt = either(has_doubt, either(ref.doubt, key.doubt)),
        };
        break;
    }
    case IR_MAP_LEN: {
        smt_sym_t ref = value(f, in->map_op.map);
        uint32_t mi = map_of(f, in->aux_type);
        if (mi == UINT32_MAX) {
            opaque(f, in, "depends on an unmodeled map");
            break;
        }
        const char *len_doubt = nullptr;
        const char *len = read_map_length_of(f, mi, ref.term, &len_doubt);
        f->vals[in->result] = (smt_sym_t){
            .term = len,
            .doubt = either(len_doubt, ref.doubt),
        };
        break;
    }
    case IR_MAP_SEED:
        exec_map_seed(f, in);
        break;
    case IR_MAP_KEYS:
    case IR_MAP_VALUES:
    case IR_MAP_ENTRIES:
        exec_map_snapshot(f, in);
        break;
    case IR_MAP_HASH_KEY:
    case IR_MAP_BUCKET_INDEX:
        opaque(f, in, "depends on a map hash");
        break;
    case IR_CONST_FN:
    case IR_CLOSURE_NEW:
        opaque(f, in, "depends on a function value");
        break;
    case IR_ALLOC:
    case IR_PTR_LOAD:
        opaque(f, in, "depends on raw memory");
        break;
    case IR_LOAD_SLOT: {
        smt_sym_t held = f->st.slots[in->slot_op.slot];
        if (held.term == nullptr) {
            opaque(f, in, "depends on a value never set");
        } else {
            f->vals[in->result] = held;
        }
        break;
    }
    case IR_STORE_SLOT:
        f->st.slots[in->slot_op.slot] = value(f, in->slot_op.val);
        break;
    case IR_SCOPE_EXIT:
        /* Variables of the scope are gone, and not worth reporting. */
        for (size_t s = 0; s < fn->slots.len; s++) {
            if (fn->slots.items[s].scope_id == in->scope_id && fn->slots.items[s].name.len > 0) {
                f->st.slots[s] = (smt_sym_t){0};
            }
        }
        break;
    case IR_TUPLE_INIT:
        (void)smt_sort(e, in->type);
        exec_construct(f, in, smt_tuple_cons(e, in->type),
                       in->struct_init.arg_start, in->struct_init.arg_count);
        break;
    case IR_TUPLE_GET: {
        smt_sym_t base = value(f, in->field_get.base);
        f->vals[in->result] = (smt_sym_t){
            .term = smt_fmt(e->arena, "(%s %s)",
                            smt_tuple_field(e, in->aux_type, in->field_get.field_index),
                            base.term),
            .doubt = base.doubt,
        };
        break;
    }
    case IR_STRUCT_INIT: {
        (void)smt_sort(e, in->type);
        exec_construct(f, in, smt_shape_cons(e, in->struct_init.shape),
                       in->struct_init.arg_start, in->struct_init.arg_count);
        break;
    }
    case IR_FIELD_GET: {
        /*
         * Left as a selection, not named: a list is known to be tainted by
         * the text of its reference, which must be the same every time.
         */
        smt_sym_t base = value(f, in->field_get.base);
        f->vals[in->result] = (smt_sym_t){
            .term = smt_fmt(e->arena, "(%s %s)",
                            smt_field_name(e, in->field_get.shape, in->field_get.field_index),
                            base.term),
            .doubt = base.doubt,
        };
        break;
    }
    case IR_FIELD_SET: {
        uint32_t slot = in->field_set.slot;
        smt_sym_t held = f->st.slots[slot];
        smt_sym_t item = value(f, in->field_set.val);
        type_id_t type = fn->slots.items[slot].type;
        if (held.term == nullptr) {
            break;
        }
        const char *next =
            update(e, held.term, type, fn->field_paths.items + in->field_set.path_start,
                   in->field_set.path_len, item.term);
        f->st.slots[slot] = (smt_sym_t){
            .term = smt_define(e, smt_sort(e, type), next),
            .doubt = either(held.doubt, item.doubt),
        };
        break;
    }
    case IR_BINOP:
        exec_binop(f, in);
        break;
    case IR_UNOP:
        exec_unop(f, in);
        break;
    case IR_CAST:
        exec_cast(f, in);
        break;
    case IR_UNION_WRAP: {
        smt_sym_t item = value(f, in->union_op.operand);
        if (in->union_op.variant_idx == UINT32_MAX) {
            const union_sig_t *us = type_union_sig(mod->types, in->aux_type);
            if (us == nullptr || us->nvariants == 0) {
                opaque(f, in, "depends on an unmodeled union");
                break;
            }
            uint32_t last = us->nvariants - 1;
            uint32_t last_dst = type_union_variant_index(mod->types, in->type, us->variants[last]);
            const char *term = smt_fmt(e->arena, "(%s (%s %s))",
                                       smt_variant_cons(e, in->type, last_dst),
                                       smt_variant_field(e, in->aux_type, last), item.term);
            for (uint32_t v = last; v-- > 0;) {
                uint32_t didx = type_union_variant_index(mod->types, in->type, us->variants[v]);
                term = smt_fmt(e->arena, "(ite ((_ is %s) %s) (%s (%s %s)) %s)",
                               smt_variant_cons(e, in->aux_type, v), item.term,
                               smt_variant_cons(e, in->type, didx),
                               smt_variant_field(e, in->aux_type, v), item.term, term);
            }
            define(f, in, term, item.doubt);
            break;
        }
        define(f, in,
               smt_fmt(e->arena, "(%s %s)",
                       smt_variant_cons(e, in->type, in->union_op.variant_idx), item.term),
               item.doubt);
        break;
    }
    case IR_UNION_TAG: {
        smt_sym_t sum = value(f, in->unop.operand);
        uint32_t n = type_sum_variant_count(mod->types, in->aux_type);
        const char *tag = smt_fmt(e->arena, "%" PRIu32, n > 0 ? n - 1 : 0);
        for (uint32_t v = n > 0 ? n - 1 : 0; v-- > 0;) {
            tag = smt_fmt(e->arena, "(ite ((_ is %s) %s) %" PRIu32 " %s)",
                          smt_variant_cons(e, in->aux_type, v), sum.term, v, tag);
        }
        define(f, in, tag, sum.doubt);
        break;
    }
    case IR_UNION_UNWRAP: {
        smt_sym_t sum = value(f, in->union_op.operand);
        define(f, in,
               smt_fmt(e->arena, "(%s %s)",
                       smt_variant_field(e, in->aux_type, in->union_op.variant_idx),
                       sum.term),
               sum.doubt);
        break;
    }
    case IR_LIST_NEW:
        exec_list_new(f, in);
        break;
    case IR_LIST_LEN: {
        smt_sym_t ref = value(f, in->unop.operand);
        uint32_t list = list_of(f, type_list_elem(mod->types, in->aux_type));
        if (list == UINT32_MAX) {
            opaque(f, in, "depends on an unmodeled list");
            break;
        }
        const char *len_doubt = nullptr;
        const char *len = read_length_of(f, list, ref.term, &len_doubt);
        f->vals[in->result] = (smt_sym_t){
            .term = len,
            .doubt = either(len_doubt, ref.doubt),
        };
        break;
    }
    case IR_LIST_GET:
        exec_list_get(f, in);
        break;
    case IR_LIST_SET:
        exec_list_set(f, in);
        break;
    case IR_LIST_PUSH:
        exec_list_push(f, in);
        break;
    case IR_STR_BUILD:
        exec_str_build(f, in);
        break;
    case IR_STR_LEN: {
        smt_sym_t s = value(f, in->unop.operand);
        define(f, in, smt_fmt(e->arena, "(str.len %s)", s.term), s.doubt);
        break;
    }
    case IR_STR_GET: {
        smt_sym_t s = value(f, in->binop.lhs);
        smt_sym_t idx = value(f, in->binop.rhs);
        const char *len = smt_fmt(e->arena, "(str.len %s)", s.term);
        const char *inside =
            smt_fmt(e->arena, "(and (<= 0 %s) (< %s %s))", idx.term, idx.term, len);
        safety(f, in, SMT_SITE_BOUNDS, "index is in bounds", "index out of bounds", inside,
               either(s.doubt, idx.doubt));
        opaque(f, in, "depends on a byte read from a string");
        break;
    }
    case IR_STR_SLICE:
    case IR_STR_CASE:
    case IR_STR_REPEAT:
    case IR_STR_JOIN:
    case IR_STR_PARSE_INT:
    case IR_STR_PARSE_FLOAT:
        opaque(f, in, "depends on a string runtime helper");
        break;
    case IR_CALL:
        smt_call(f, in);
        break;
    case IR_SPAWN:
        smt_spawn(f, in);
        break;
    case IR_JOIN:
        smt_join(f, in);
        break;
    case IR_JOIN_FRAME_ENTER:
        smt_join_frame_enter(f, in);
        break;
    case IR_JOIN_FRAME_EXIT:
        smt_join_frame_exit(f, in);
        break;
    case IR_CALL_INDIRECT:
        if (f->mode == SMT_WALK_CHECK || f->mode == SMT_WALK_OBLIGE) {
            const char *call = smt_fmt(e->arena, "%s: a call of a function value",
                                       smt_line(e, in->node));
            smt_oblige(f, SMT_SITE_NONE, UINT32_MAX, call, call, nullptr, "false", nullptr,
                       "the preconditions of an unknown function cannot be checked");
        }
        uint32_t frame_uid = f->st.join_frames != nullptr ? f->st.join_frames->uid : UINT32_MAX;
        for (uint32_t i = 0; i < e->prog->nlists; i++) {
            const char *why = "depends on what a function value changed";
            const char *len = smt_fresh(e, "heap");
            const char *data = smt_fresh(e, "heap");
            smt_sb_printf(&e->body,
                          "(declare-const %s (Array Int Int))\n"
                          "(declare-const %s (Array Int (Array Int %s)))\n",
                          len, data, smt_sort(e, e->prog->lists[i]));
            f->st.len[i].term = len;
            f->st.data[i].term = data;
            smt_taint(e, &f->st.len[i], nullptr, why);
            smt_taint(e, &f->st.data[i], nullptr, why);
            smt_add_writer(e, &f->st.len[i], UINT32_MAX, frame_uid, nullptr, f->pc, why);
            smt_add_writer(e, &f->st.data[i], UINT32_MAX, frame_uid, nullptr, f->pc, why);
            smt_detach_owner_list(e, &f->st, i, nullptr);
            smt_invalidate_tasks(f, i, nullptr,
                                 "depends on a list concurrently written while a task runs");
        }
        for (uint32_t m = 0; m < e->prog->nmaps; m++) {
            const char *why = "depends on what a function value changed";
            smt_forget_map_ref(f, m, nullptr, why);
            smt_add_writer(e, &f->st.mlen[m], UINT32_MAX, frame_uid, nullptr, f->pc, why);
            smt_add_writer(e, &f->st.mhas[m], UINT32_MAX, frame_uid, nullptr, f->pc, why);
            smt_add_writer(e, &f->st.mval[m], UINT32_MAX, frame_uid, nullptr, f->pc, why);
            smt_invalidate_map_tasks(f, m, nullptr,
                                     "depends on a map concurrently written while a task runs");
        }
        if (in->result != IR_VAL_NONE) {
            opaque(f, in, "depends on the result of a function value");
        }
        break;
    case IR_NOW_MS:
        opaque(f, in, "depends on the clock");
        break;
    case IR_RTCALL:
        if (in->result != IR_VAL_NONE) {
            opaque(f, in, "depends on a runtime call");
        }
        break;
    case IR_CHECK:
        exec_check(f, in);
        break;
    case IR_PRINT:
    case IR_SLEEP_MS:
    case IR_SCOPE_ENTER:
    case IR_REGION_ENTER:
    case IR_REGION_EXIT:
    case IR_RETAIN:
    case IR_RELEASE:
    case IR_RELEASE_SLOT:
    case IR_LIST_RESERVE:
    case IR_PTR_STORE:
        break;
    }
}
