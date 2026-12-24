/*
 * ir/rc/rc.c - Insertion of retains and releases.
 *
 * Ownership convention
 * --------------------
 * - A slot owns one count of what it holds, except the slots of borrowed
 *   parameters and of captures. It is released before it is overwritten and
 *   where its scope ends.
 * - What an instruction creates or a call returns comes with one count.
 * - An instruction borrows an operand, or takes a count of it (`rc_inst_uses`).
 *
 * Values live in one block, so what happens to each is known. One of two things
 * holds for a value:
 *
 * - It is backed: what it was read from (a slot, a value it is part of, or a
 *   list) keeps it alive for as long as it is borrowed. It is retained only
 *   once for each use that takes a count.
 * - It is owned: it has a count of its own. The last use takes that one, or it
 *   is released after the last use, also of values that it backs.
 *
 * The last read of a slot moves its count to the value and clears the slot, and
 * the last use of a union moves its count to the payload.
 */

#include "ir/rc/internal.h"

#include <stdint.h>

static constexpr uint32_t NOWHERE = UINT32_MAX;

/* What is known of a value that may be counted. Places are indexes of
 * instructions in its block, where the terminator comes last. */
typedef struct value_t {
    type_id_t type;
    uint32_t takes;       /* uses that take a count */
    uint32_t last_take;
    uint32_t last_borrow; /* or where it is defined */
    uint32_t end;         /* the last borrow of it or of a value it backs */
    bool owned;
    bool counted;         /* owned, and comes with its count */
    bool given;           /* owned, and its payload took the count */
    bool in_list;         /* backed by a list, which must not change */
    ir_val_t backing;     /* the owned value that backs it, or IR_VAL_NONE */
    ir_slot_id_t slot;    /* what backs it otherwise */
    ir_val_t next;        /* that is released at the same place */
} value_t;

typedef struct pass_t {
    arena_t *arena;
    const ir_module_t *mod;
    ir_fn_t *fn;
    const bool *val_rc;
    const bool *slot_rc;
    const bool *const *param_borrowed;
    value_t *vals;
    bool *live;            /* [block * slots + slot]: read before it is written, from the start */
    uint32_t *slot_end;    /* the last borrow of values that a slot backs, in this block */
    bool *cleared;         /* slots that are known to be empty, in this block */
    ir_inst_array_t out;
    rc_use_array_t uses;
} pass_t;

static bool push_op(pass_t *p, ir_op_t op, ir_val_t v) {
    ir_inst_t in = {
        .op = op,
        .tok_op = TOK_EOF,
        .result = IR_VAL_NONE,
        .type = TYPE_UNIT,
        .aux_type = p->vals[v].type,
        .unop = {.operand = v},
    };
    return array_push(p->arena, &p->out, in);
}

static bool push_release_slot(pass_t *p, ir_slot_id_t s, uint8_t flags) {
    ir_inst_t in = {
        .op = IR_RELEASE_SLOT,
        .tok_op = TOK_EOF,
        .flags = flags,
        .result = IR_VAL_NONE,
        .type = TYPE_UNIT,
        .aux_type = p->fn->slots.items[s].type,
        .slot_op = {.slot = s, .val = IR_VAL_NONE},
    };
    return array_push(p->arena, &p->out, in);
}

static const ir_inst_t *inst_at(const pass_t *p, const ir_block_t *blk, uint32_t i) {
    return &p->fn->insts.items[blk->first_inst + i];
}

static bool is_counted(const pass_t *p, ir_val_t v) {
    return v < p->fn->nvalues && p->val_rc[v];
}

static bool owns_slot(const pass_t *p, ir_slot_id_t s) {
    return s < p->fn->slots.len && p->slot_rc[s] &&
           !rc_param_is_borrowed(p->fn, p->param_borrowed, s);
}

/* The slot that `in` reads, or else NOWHERE. Setting a field needs the others. */
static ir_slot_id_t slot_read(const ir_inst_t *in) {
    return in->op == IR_LOAD_SLOT   ? in->slot_op.slot
           : in->op == IR_FIELD_SET ? in->field_set.slot
                                    : NOWHERE;
}

/* Whether a block from its instruction `i` on reads a slot before writing it. */
static bool reads_slot(const pass_t *p, size_t b, uint32_t i, ir_slot_id_t s) {
    const ir_block_t *blk = &p->fn->blocks.items[b];
    for (; i < blk->inst_count; i++) {
        const ir_inst_t *in = inst_at(p, blk, i);
        if (slot_read(in) == s) {
            return true;
        }
        if (in->op == IR_STORE_SLOT && in->slot_op.slot == s) {
            return false;
        }
    }
    size_t ns = p->fn->slots.len;
    return (blk->term.kind == IR_TERM_BR || blk->term.kind == IR_TERM_COND_BR) &&
           (p->live[blk->term.target * ns + s] ||
            (blk->term.kind == IR_TERM_COND_BR && p->live[blk->term.else_bb * ns + s]));
}

static void find_live_slots(pass_t *p) {
    size_t ns = p->fn->slots.len;
    for (bool changed = true; changed;) {
        changed = false;
        for (size_t b = p->fn->blocks.len; b-- > 0;) {
            for (ir_slot_id_t s = 0; s < ns; s++) {
                if (!p->live[b * ns + s] && owns_slot(p, s) && reads_slot(p, b, 0, s)) {
                    p->live[b * ns + s] = true;
                    changed = true;
                }
            }
        }
    }
}

static bool find_uses(pass_t *p, const ir_block_t *blk) {
    for (uint32_t i = 0; i < blk->inst_count; i++) {
        const ir_inst_t *in = inst_at(p, blk, i);
        if (!rc_inst_uses(p->arena, p->mod, p->fn, in, p->param_borrowed, &p->uses)) {
            return false;
        }
        for (size_t u = 0; u < p->uses.len; u++) {
            value_t *v = &p->vals[p->uses.items[u].val];
            if (p->uses.items[u].takes) {
                v->takes++;
                v->last_take = i;
            } else {
                v->last_borrow = i;
            }
        }
        if (in->result < p->fn->nvalues) {
            p->vals[in->result] = (value_t){
                .type = in->type,
                .last_borrow = i,
                .backing = IR_VAL_NONE,
                .slot = NOWHERE,
            };
        }
    }
    if (blk->term.kind == IR_TERM_RET && blk->term.ret_val < p->fn->nvalues) {
        p->vals[blk->term.ret_val].takes++;
        p->vals[blk->term.ret_val].last_take = blk->inst_count;
    }
    return true;
}

/* Whether the payload that instruction `i` reads can have the count of `u`. */
static bool can_give(const pass_t *p, const ir_block_t *blk, uint32_t i, ir_val_t u) {
    const ir_inst_t *in = inst_at(p, blk, i);
    const value_t *v = &p->vals[u];
    return in->op == IR_UNION_UNWRAP && in->union_op.operand == u && v->takes == 0 &&
           v->last_borrow == i && v->end <= i && is_counted(p, in->result) &&
           p->vals[in->result].takes > 0;
}

/* Whether the load at `i` can have the count of its slot, and has a use for it. */
static bool can_move(const pass_t *p, size_t b, uint32_t i, ir_val_t v) {
    const ir_block_t *blk = &p->fn->blocks.items[b];
    ir_slot_id_t s = inst_at(p, blk, i)->slot_op.slot;
    return owns_slot(p, s) && p->slot_end[s] <= i &&
           (p->vals[v].takes > 0 || can_give(p, blk, p->vals[v].last_borrow, v)) &&
           !reads_slot(p, b, i + 1, s);
}

/* Whether what backs `v`, defined at `i`, does so while it is borrowed. */
static bool stays_backed(const pass_t *p, const ir_block_t *blk, uint32_t i, const value_t *v) {
    for (uint32_t j = i + 1; j <= v->last_borrow; j++) {
        const ir_inst_t *in = inst_at(p, blk, j);
        if ((v->in_list && rc_inst_may_change_list(in)) ||
            (v->slot != NOWHERE && j < v->last_borrow && rc_inst_may_clobber_slot(in, v->slot))) {
            return false;
        }
    }
    return true;
}

/* Decides who holds the count of the value defined at `i`. */
static void classify(pass_t *p, size_t b, uint32_t i) {
    const ir_block_t *blk = &p->fn->blocks.items[b];
    const ir_inst_t *in = inst_at(p, blk, i);
    value_t *v = &p->vals[in->result];
    v->end = v->last_borrow;
    ir_val_t base = IR_VAL_NONE;
    switch (in->op) {
    case IR_LOAD_SLOT:
        if (can_move(p, b, i, in->result)) {
            v->owned = v->counted = true;
            return;
        }
        v->slot = in->slot_op.slot;
        break;
    case IR_FIELD_GET:
    case IR_TUPLE_GET:
        base = in->field_get.base;
        break;
    case IR_LIST_GET:
        base = in->binop.lhs;
        break;
    case IR_UNION_UNWRAP:
        base = in->union_op.operand;
        if (p->vals[base].owned && can_give(p, blk, i, base)) {
            p->vals[base].given = true;
            v->owned = v->counted = true;
            return;
        }
        break;
    case IR_MAP_GET:
        v->owned = true;
        return;
    default:
        v->owned = v->counted = true;
        return;
    }
    if (base != IR_VAL_NONE) {
        const value_t *of = &p->vals[base];
        v->backing = of->owned ? base : of->backing;
        v->slot = of->owned ? NOWHERE : of->slot;
        v->in_list = in->op == IR_LIST_GET || (!of->owned && of->in_list);
    }
    if (!stays_backed(p, blk, i, v)) {
        v->owned = true;
        return;
    }
    uint32_t *end = v->backing != IR_VAL_NONE ? &p->vals[v->backing].end : &p->slot_end[v->slot];
    if (*end < v->last_borrow) {
        *end = v->last_borrow;
    }
}

/* Writes a block with its retains and releases. */
static bool rewrite_block(pass_t *p, size_t b) {
    ir_fn_t *fn = p->fn;
    ir_block_t *blk = &fn->blocks.items[b];
    for (size_t s = 0; s < fn->slots.len; s++) {
        p->slot_end[s] = 0;
        p->cleared[s] = false;
    }
    if (!find_uses(p, blk)) {
        return false;
    }
    for (uint32_t i = 0; i < blk->inst_count; i++) {
        if (is_counted(p, inst_at(p, blk, i)->result)) {
            classify(p, b, i);
        }
    }
    /* The values to release after each instruction. */
    ir_val_t *release = arena_alloc(p->arena, (blk->inst_count + 1) * sizeof *release);
    if (release == nullptr) {
        return false;
    }
    for (uint32_t i = 0; i < blk->inst_count; i++) {
        release[i] = IR_VAL_NONE;
    }
    uint32_t first = (uint32_t)p->out.len;
    for (uint32_t i = 0; i < blk->inst_count; i++) {
        ir_inst_t in = *inst_at(p, blk, i);
        if (in.op == IR_STORE_SLOT && owns_slot(p, in.slot_op.slot)) {
            ir_slot_id_t s = in.slot_op.slot;
            if (!p->cleared[s] && !push_release_slot(p, s, 0)) {
                return false;
            }
            p->cleared[s] = false;
        }
        /* A region of the same scope ends first, and releases the slots. */
        bool ends_scope = in.op == IR_REGION_EXIT ||
                          (in.op == IR_SCOPE_EXIT &&
                           !(i > 0 && inst_at(p, blk, i - 1)->op == IR_REGION_EXIT &&
                             inst_at(p, blk, i - 1)->scope_id == in.scope_id));
        for (ir_slot_id_t s = 0; ends_scope && s < fn->slots.len; s++) {
            if (fn->slots.items[s].scope_id == in.scope_id && owns_slot(p, s) && !p->cleared[s] &&
                !push_release_slot(p, s, 0)) {
                return false;
            }
        }
        if (!array_push(p->arena, &p->out, in)) {
            return false;
        }
        if (is_counted(p, in.result) && ir_type_is_rc_capable(p->mod, in.type)) {
            value_t *v = &p->vals[in.result];
            if (in.op == IR_LOAD_SLOT && v->owned && v->counted) {
                p->cleared[in.slot_op.slot] = true;
                if (!push_release_slot(p, in.slot_op.slot, IR_F_MOVED)) {
                    return false;
                }
            }
            uint32_t need = v->takes;
            if (v->owned) {
                bool last_takes = v->given || (v->takes > 0 && v->last_take > v->end);
                if (!last_takes) {
                    v->next = release[v->end];
                    release[v->end] = in.result;
                }
                need += !last_takes || v->given;
                need -= v->counted;
            }
            for (; need > 0; need--) {
                if (!push_op(p, IR_RETAIN, in.result)) {
                    return false;
                }
            }
        }
        for (ir_val_t v = release[i]; v != IR_VAL_NONE; v = p->vals[v].next) {
            if (!push_op(p, IR_RELEASE, v)) {
                return false;
            }
        }
    }
    blk->first_inst = first;
    blk->inst_count = (uint32_t)(p->out.len - first);
    return true;
}

static bool insert_rc_for_fn(pass_t *p) {
    ir_fn_t *fn = p->fn;
    bool any = false;
    for (size_t s = 0; s < fn->slots.len; s++) {
        any = any || p->slot_rc[s];
    }
    for (uint32_t v = 0; v < fn->nvalues; v++) {
        any = any || p->val_rc[v];
    }
    if (!any) {
        return true;
    }
    size_t ns = fn->slots.len + 1;
    p->vals = arena_alloc_zeroed(p->arena, (fn->nvalues + 1) * sizeof *p->vals);
    p->live = arena_alloc_zeroed(p->arena, fn->blocks.len * ns * sizeof *p->live);
    p->slot_end = arena_alloc(p->arena, ns * sizeof *p->slot_end);
    p->cleared = arena_alloc(p->arena, ns * sizeof *p->cleared);
    if (p->vals == nullptr || p->live == nullptr || p->slot_end == nullptr ||
        p->cleared == nullptr ||
        !array_reserve(p->arena, &p->out, fn->insts.len + fn->slots.len * 4 + 16)) {
        return false;
    }
    find_live_slots(p);
    for (size_t b = 0; b < fn->blocks.len; b++) {
        if (!rewrite_block(p, b)) {
            return false;
        }
    }
    fn->insts = p->out;
    return true;
}

bool ir_insert_rc(arena_t *arena, ir_module_t *mod, const bool *const *param_borrowed) {
    bool **val_rc = nullptr;
    bool **slot_rc = nullptr;
    if (!rc_compute_may_be_rc(arena, mod, &val_rc, &slot_rc)) {
        mod->oom = true;
        return false;
    }
    for (size_t f = 0; f < mod->fns.len; f++) {
        pass_t p = {
            .arena = arena,
            .mod = mod,
            .fn = &mod->fns.items[f],
            .val_rc = val_rc[f],
            .slot_rc = slot_rc[f],
            .param_borrowed = param_borrowed,
        };
        if (!insert_rc_for_fn(&p)) {
            mod->oom = true;
            return false;
        }
    }
    return true;
}
