/*
 * smt/effects.c - What each function does besides returning.
 *
 * A caller that knows a callee only by its contracts must forget what the
 * callee may change: the lists it pushes to or writes into. Those are
 * named from the callee's parameters where possible (`p`, `p.items`), so
 * that only the caller's matching lists are forgotten; a list reached any
 * other way means every list of that element type.
 */

#include "smt/internal.h"

#include <string.h>

uint32_t *smt_defs(arena_t *arena, const ir_fn_t *fn) {
    size_t n = (size_t)fn->nvalues + 1;
    uint32_t *defs = arena_alloc(arena, n * sizeof *defs);
    if (defs == nullptr) {
        return nullptr;
    }
    memset(defs, 0xFF, n * sizeof *defs);
    for (size_t i = 0; i < fn->insts.len; i++) {
        ir_val_t result = fn->insts.items[i].result;
        if (result < fn->nvalues) {
            defs[result] = (uint32_t)i;
        }
    }
    return defs;
}

smt_origin_t smt_origin(const ir_fn_t *fn, const uint32_t *defs, const smt_origin_t *slots,
                        ir_val_t v) {
    smt_origin_t any = {.kind = SMT_ORG_ANY};
    if (v >= fn->nvalues || defs[v] == UINT32_MAX) {
        return any;
    }
    const ir_inst_t *in = &fn->insts.items[defs[v]];
    switch (in->op) {
    case IR_LOAD_SLOT:
        return slots[in->slot_op.slot];
    case IR_LIST_NEW:
    case IR_MAP_NEW:
        return (smt_origin_t){.kind = SMT_ORG_LOCAL};
    case IR_MAP_PUT:
        return smt_origin(fn, defs, slots, in->map_op.map);
    case IR_FIELD_GET:
    case IR_TUPLE_GET: {
        smt_origin_t o = smt_origin(fn, defs, slots, in->field_get.base);
        if (o.kind != SMT_ORG_ROOT || o.path_len >= SMT_MAX_PATH) {
            return any;
        }
        o.path[o.path_len++] = in->field_get.field_index;
        return o;
    }
    default:
        return any;
    }
}

smt_origin_t smt_origin_join(smt_origin_t a, smt_origin_t b) {
    if (a.kind == SMT_ORG_NONE) {
        return b;
    }
    if (b.kind == SMT_ORG_NONE) {
        return a;
    }
    bool same = a.kind == b.kind && a.kind != SMT_ORG_ANY;
    if (same && a.kind == SMT_ORG_ROOT) {
        same = a.root == b.root && a.path_len == b.path_len &&
               memcmp(a.path, b.path, a.path_len * sizeof a.path[0]) == 0;
    }
    return same ? a : (smt_origin_t){.kind = SMT_ORG_ANY};
}

static bool same_write(const smt_write_t *a, const smt_write_t *b) {
    if (a->elem != b->elem || a->is_map != b->is_map || a->len != b->len || a->any != b->any) {
        return false;
    }
    if (a->any) {
        return true;
    }
    return a->param == b->param && a->path_len == b->path_len &&
           memcmp(a->path, b->path, a->path_len * sizeof a->path[0]) == 0;
}

bool smt_add_write(arena_t *arena, smt_write_array_t *writes, smt_write_t w) {
    for (size_t i = 0; i < writes->len; i++) {
        if (same_write(&writes->items[i], &w)) {
            return true;
        }
    }
    return array_push(arena, writes, w);
}

/* A change of the list or map at `o`; one allocated here concerns no one else. */
static bool add_at_ex(arena_t *arena, smt_write_array_t *out, smt_origin_t o, type_id_t elem,
                      bool is_map, bool len) {
    if (o.kind == SMT_ORG_LOCAL) {
        return true;
    }
    smt_write_t w = {.elem = elem, .is_map = is_map, .len = len, .any = o.kind != SMT_ORG_ROOT};
    if (!w.any) {
        w.param = o.root;
        w.path_len = o.path_len;
        memcpy(w.path, o.path, sizeof w.path);
    }
    return smt_add_write(arena, out, w);
}

static bool add_at(arena_t *arena, smt_write_array_t *out, smt_origin_t o, type_id_t elem,
                   bool len) {
    return add_at_ex(arena, out, o, elem, false, len);
}

bool smt_inst_writes(smt_program_t *prog, const ir_fn_t *fn, const uint32_t *defs,
                     const smt_origin_t *slots, const ir_inst_t *in, smt_write_array_t *out) {
    arena_t *arena = prog->arena;
    switch (in->op) {
    case IR_LIST_PUSH:
        return add_at(arena, out, smt_origin(fn, defs, slots, in->binop.lhs), in->aux_type,
                      true);
    case IR_LIST_SET:
        return add_at(arena, out, smt_origin(fn, defs, slots, in->list_set.list),
                      in->aux_type, false);
    case IR_MAP_PUT:
    case IR_MAP_REMOVE:
    case IR_MAP_SEED:
        return add_at_ex(arena, out, smt_origin(fn, defs, slots, in->map_op.map), in->aux_type,
                         true, true);
    case IR_CALL: {
        if (in->call.target >= prog->mod->fns.len) {
            return true;
        }
        const smt_write_array_t *writes = &prog->fx[in->call.target].writes;
        /* A recursive callee's list is this one's: take its length first. */
        size_t n = writes->len;
        for (size_t i = 0; i < n; i++) {
            smt_write_t w = writes->items[i];
            smt_origin_t o = {.kind = SMT_ORG_ANY};
            if (!w.any && w.param < in->call.arg_count) {
                o = smt_origin(fn, defs, slots, fn->args.items[in->call.arg_start + w.param]);
                for (uint32_t p = 0; p < w.path_len && o.kind == SMT_ORG_ROOT; p++) {
                    if (o.path_len >= SMT_MAX_PATH) {
                        o.kind = SMT_ORG_ANY;
                    } else {
                        o.path[o.path_len++] = w.path[p];
                    }
                }
            }
            if (!add_at_ex(arena, out, o, w.elem, w.is_map, w.len)) {
                return false;
            }
        }
        return true;
    }
    case IR_SPAWN: {
        if (in->spawn.target >= prog->mod->fns.len) {
            return true;
        }
        const smt_write_array_t *writes = &prog->fx[in->spawn.target].writes;
        size_t n = writes->len;
        for (size_t i = 0; i < n; i++) {
            smt_write_t w = writes->items[i];
            smt_origin_t o = {.kind = SMT_ORG_ANY};
            if (!w.any && w.param < in->spawn.arg_count) {
                o = smt_origin(fn, defs, slots, fn->args.items[in->spawn.arg_start + w.param]);
                for (uint32_t p = 0; p < w.path_len && o.kind == SMT_ORG_ROOT; p++) {
                    if (o.path_len >= SMT_MAX_PATH) {
                        o.kind = SMT_ORG_ANY;
                    } else {
                        o.path[o.path_len++] = w.path[p];
                    }
                }
            }
            if (!add_at_ex(arena, out, o, w.elem, w.is_map, w.len)) {
                return false;
            }
        }
        return true;
    }
    case IR_CALL_INDIRECT:
        for (uint32_t i = 0; i < prog->nlists; i++) {
            smt_write_t w = {.elem = prog->lists[i], .len = true, .any = true};
            if (!smt_add_write(arena, out, w)) {
                return false;
            }
        }
        for (uint32_t i = 0; i < prog->nmaps; i++) {
            smt_write_t w = {.elem = prog->maps[i], .is_map = true, .len = true, .any = true};
            if (!smt_add_write(arena, out, w)) {
                return false;
            }
        }
        return true;
    default:
        return true;
    }
}

static bool has_list_rec(const ir_module_t *mod, type_id_t type, uint32_t depth) {
    if (depth > 16) {
        return true;
    }
    const type_t *t = type_get(mod->types, type);
    if (t == nullptr) {
        return false;
    }
    if (t->kind == TYPE_KIND_LIST) {
        return true;
    }
    if (t->kind == TYPE_KIND_MAP) {
        const map_sig_t *ms = type_map_sig(mod->types, type);
        return ms != nullptr &&
               (has_list_rec(mod, ms->key, depth + 1) || has_list_rec(mod, ms->val, depth + 1));
    }
    if (t->kind == TYPE_KIND_TUPLE) {
        const tuple_sig_t *ts = type_tuple_sig(mod->types, type);
        for (uint32_t i = 0; ts != nullptr && i < ts->nelems; i++) {
            if (has_list_rec(mod, ts->elems[i], depth + 1)) {
                return true;
            }
        }
        return false;
    }
    if (t->kind == TYPE_KIND_SHAPE) {
        const shape_info_t *shape = &mod->shapes->items[t->shape_id];
        for (uint32_t f = 0; f < shape->nfields; f++) {
            if (has_list_rec(mod, ir_field_type(mod, t->shape_id, f), depth + 1)) {
                return true;
            }
        }
        return false;
    }
    uint32_t n = type_sum_variant_count(mod->types, type);
    for (uint32_t v = 0; v < n; v++) {
        if (has_list_rec(mod, type_sum_variant_type(mod->types, type, v), depth + 1)) {
            return true;
        }
    }
    return false;
}

bool smt_type_has_list(const ir_module_t *mod, type_id_t type) {
    return has_list_rec(mod, type, 0);
}

static bool has_map_rec(const ir_module_t *mod, type_id_t type, uint32_t depth) {
    if (depth > 16) {
        return true;
    }
    const type_t *t = type_get(mod->types, type);
    if (t == nullptr) {
        return false;
    }
    if (t->kind == TYPE_KIND_MAP) {
        return true;
    }
    if (t->kind == TYPE_KIND_LIST) {
        return has_map_rec(mod, t->elem_type, depth + 1);
    }
    if (t->kind == TYPE_KIND_TUPLE) {
        const tuple_sig_t *ts = type_tuple_sig(mod->types, type);
        for (uint32_t i = 0; ts != nullptr && i < ts->nelems; i++) {
            if (has_map_rec(mod, ts->elems[i], depth + 1)) {
                return true;
            }
        }
        return false;
    }
    if (t->kind == TYPE_KIND_SHAPE) {
        const shape_info_t *shape = &mod->shapes->items[t->shape_id];
        for (uint32_t f = 0; f < shape->nfields; f++) {
            if (has_map_rec(mod, ir_field_type(mod, t->shape_id, f), depth + 1)) {
                return true;
            }
        }
        return false;
    }
    uint32_t n = type_sum_variant_count(mod->types, type);
    for (uint32_t v = 0; v < n; v++) {
        if (has_map_rec(mod, type_sum_variant_type(mod->types, type, v), depth + 1)) {
            return true;
        }
    }
    return false;
}

bool smt_type_has_map(const ir_module_t *mod, type_id_t type) {
    return has_map_rec(mod, type, 0);
}

bool smt_type_has_heap(const ir_module_t *mod, type_id_t type) {
    return smt_type_has_list(mod, type) || smt_type_has_map(mod, type);
}

static bool has_list_of(const ir_module_t *mod, type_id_t type, type_id_t list_type,
                        uint32_t depth) {
    if (type == list_type || depth > 16) {
        return true;
    }
    const type_t *t = type_get(mod->types, type);
    if (t == nullptr) {
        return false;
    }
    if (t->kind == TYPE_KIND_LIST) {
        return has_list_of(mod, t->elem_type, list_type, depth + 1);
    }
    if (t->kind == TYPE_KIND_MAP) {
        const map_sig_t *ms = type_map_sig(mod->types, type);
        return ms != nullptr &&
               (has_list_of(mod, ms->key, list_type, depth + 1) ||
                has_list_of(mod, ms->val, list_type, depth + 1));
    }
    if (t->kind == TYPE_KIND_TUPLE) {
        const tuple_sig_t *ts = type_tuple_sig(mod->types, type);
        for (uint32_t i = 0; ts != nullptr && i < ts->nelems; i++) {
            if (has_list_of(mod, ts->elems[i], list_type, depth + 1)) {
                return true;
            }
        }
        return false;
    }
    if (t->kind == TYPE_KIND_SHAPE) {
        const shape_info_t *shape = &mod->shapes->items[t->shape_id];
        for (uint32_t f = 0; f < shape->nfields; f++) {
            if (has_list_of(mod, ir_field_type(mod, t->shape_id, f), list_type, depth + 1)) {
                return true;
            }
        }
        return false;
    }
    uint32_t n = type_sum_variant_count(mod->types, type);
    for (uint32_t v = 0; v < n; v++) {
        if (has_list_of(mod, type_sum_variant_type(mod->types, type, v), list_type,
                        depth + 1)) {
            return true;
        }
    }
    return false;
}

bool smt_type_has_list_of(const ir_module_t *mod, type_id_t type, type_id_t list_type) {
    return has_list_of(mod, type, list_type, 0);
}

static bool has_fn(const ir_module_t *mod, type_id_t type, uint32_t depth) {
    if (depth > 16) {
        return true;
    }
    const type_t *t = type_get(mod->types, type);
    if (t == nullptr) {
        return false;
    }
    if (t->kind == TYPE_KIND_FN || t->kind == TYPE_KIND_CLOSURE) {
        return true;
    }
    if (t->kind == TYPE_KIND_LIST) {
        return has_fn(mod, t->elem_type, depth + 1);
    }
    if (t->kind == TYPE_KIND_MAP) {
        const map_sig_t *ms = type_map_sig(mod->types, type);
        return ms != nullptr && (has_fn(mod, ms->key, depth + 1) || has_fn(mod, ms->val, depth + 1));
    }
    if (t->kind == TYPE_KIND_TUPLE) {
        const tuple_sig_t *ts = type_tuple_sig(mod->types, type);
        for (uint32_t i = 0; ts != nullptr && i < ts->nelems; i++) {
            if (has_fn(mod, ts->elems[i], depth + 1)) {
                return true;
            }
        }
        return false;
    }
    if (t->kind == TYPE_KIND_SHAPE) {
        const shape_info_t *shape = &mod->shapes->items[t->shape_id];
        for (uint32_t f = 0; f < shape->nfields; f++) {
            if (has_fn(mod, ir_field_type(mod, t->shape_id, f), depth + 1)) {
                return true;
            }
        }
        return false;
    }
    uint32_t n = type_sum_variant_count(mod->types, type);
    for (uint32_t v = 0; v < n; v++) {
        if (has_fn(mod, type_sum_variant_type(mod->types, type, v), depth + 1)) {
            return true;
        }
    }
    return false;
}

bool smt_type_has_fn(const ir_module_t *mod, type_id_t type) {
    return has_fn(mod, type, 0);
}

/* A type nested deeper than this is taken to hold a float. */
static bool has_float(const ir_module_t *mod, type_id_t type, uint32_t depth) {
    const type_t *t = type_get(mod->types, type);
    if (type_is_float(type) || depth > 8) {
        return true;
    }
    if (t == nullptr) {
        return false;
    }
    if (t->kind == TYPE_KIND_LIST) {
        return has_float(mod, t->elem_type, depth + 1);
    }
    if (t->kind == TYPE_KIND_MAP) {
        const map_sig_t *ms = type_map_sig(mod->types, type);
        return ms != nullptr &&
               (has_float(mod, ms->key, depth + 1) || has_float(mod, ms->val, depth + 1));
    }
    if (t->kind == TYPE_KIND_TUPLE) {
        const tuple_sig_t *ts = type_tuple_sig(mod->types, type);
        for (uint32_t i = 0; ts != nullptr && i < ts->nelems; i++) {
            if (has_float(mod, ts->elems[i], depth + 1)) {
                return true;
            }
        }
        return false;
    }
    if (t->kind == TYPE_KIND_SHAPE) {
        const shape_info_t *shape = &mod->shapes->items[t->shape_id];
        for (uint32_t f = 0; f < shape->nfields; f++) {
            if (has_float(mod, ir_field_type(mod, t->shape_id, f), depth + 1)) {
                return true;
            }
        }
        return false;
    }
    uint32_t n = type_sum_variant_count(mod->types, type);
    for (uint32_t v = 0; v < n; v++) {
        if (has_float(mod, type_sum_variant_type(mod->types, type, v), depth + 1)) {
            return true;
        }
    }
    return false;
}

bool smt_type_has_float(const ir_module_t *mod, type_id_t type) {
    return has_float(mod, type, 0);
}

uint32_t smt_list_index(const smt_program_t *prog, type_id_t elem) {
    for (uint32_t i = 0; i < prog->nlists; i++) {
        if (prog->lists[i] == elem) {
            return i;
        }
    }
    return UINT32_MAX;
}

uint32_t smt_map_index(const smt_program_t *prog, type_id_t map_type) {
    for (uint32_t i = 0; i < prog->nmaps; i++) {
        if (prog->maps[i] == map_type) {
            return i;
        }
    }
    return UINT32_MAX;
}

/*
 * The origin of each slot of `fn` as its own caller sees it: parameters are
 * roots until something else is stored in them.
 */
static smt_origin_t *summary_slots(smt_program_t *prog, const ir_fn_t *fn,
                                   const uint32_t *defs) {
    smt_origin_t *slots = arena_alloc_zeroed(prog->arena, (fn->slots.len + 1) * sizeof *slots);
    if (slots == nullptr) {
        return nullptr;
    }
    for (uint32_t i = 0; i < fn->nparams; i++) {
        slots[fn->params[i]] = (smt_origin_t){.kind = SMT_ORG_ROOT, .root = i};
    }
    for (uint32_t i = 0; i < fn->ncaptures; i++) {
        /* For tasks (`nparams == 0`), track each capture as a root so spawners
         * know precisely which captured lists the task may mutate concurrently. */
        slots[fn->captures[i]] = fn->is_task
                                     ? (smt_origin_t){.kind = SMT_ORG_ROOT, .root = i}
                                     : (smt_origin_t){.kind = SMT_ORG_ANY};
    }
    for (bool changed = true; changed;) {
        changed = false;
        for (size_t i = 0; i < fn->insts.len; i++) {
            const ir_inst_t *in = &fn->insts.items[i];
            ir_slot_id_t slot;
            smt_origin_t o;
            if (in->op == IR_STORE_SLOT) {
                slot = in->slot_op.slot;
                o = smt_origin(fn, defs, slots, in->slot_op.val);
            } else if (in->op == IR_FIELD_SET &&
                       smt_type_has_heap(prog->mod, fn->slots.items[in->field_set.slot].type)) {
                /* A list or map field may now be another container. */
                slot = in->field_set.slot;
                o = (smt_origin_t){.kind = SMT_ORG_ANY};
            } else {
                continue;
            }
            smt_origin_t joined = smt_origin_join(slots[slot], o);
            if (memcmp(&joined, &slots[slot], sizeof joined) != 0) {
                slots[slot] = joined;
                changed = true;
            }
        }
    }
    return slots;
}

/* True when `in` reads container length or elements, leaving calls aside. */
static bool reads_list_len(const ir_inst_t *in) {
    return in->op == IR_LIST_LEN || in->op == IR_MAP_LEN || in->op == IR_MAP_SEED ||
           in->op == IR_MAP_PUT || in->op == IR_MAP_REMOVE || in->op == IR_MAP_KEYS ||
           in->op == IR_MAP_VALUES || in->op == IR_MAP_ENTRIES || in->op == IR_STR_JOIN;
}

static bool reads_list_data(const ir_module_t *mod, const ir_inst_t *in) {
    if (in->op == IR_LIST_GET || in->op == IR_MAP_GET || in->op == IR_MAP_HAS ||
        in->op == IR_MAP_REMOVE || in->op == IR_MAP_PUT || in->op == IR_MAP_KEYS ||
        in->op == IR_MAP_VALUES || in->op == IR_MAP_ENTRIES || in->op == IR_STR_JOIN) {
        return true;
    }
    return in->op == IR_BINOP && smt_type_has_heap(mod, in->aux_type);
}

/* Marks in `seen` every function `id` calls, directly or through calls. */
static void reach(const ir_module_t *mod, uint32_t id, bool *seen) {
    const ir_fn_t *fn = &mod->fns.items[id];
    for (size_t i = 0; i < fn->insts.len; i++) {
        const ir_inst_t *in = &fn->insts.items[i];
        if (in->op == IR_CALL && in->call.target < mod->fns.len && !seen[in->call.target]) {
            seen[in->call.target] = true;
            reach(mod, in->call.target, seen);
        } else if (in->op == IR_SPAWN && in->spawn.target < mod->fns.len &&
                   !seen[in->spawn.target]) {
            seen[in->spawn.target] = true;
            reach(mod, in->spawn.target, seen);
        }
    }
}

/* Maps writes from `src` through argument values `fn->args[arg_start..]` into `out`. */
bool smt_map_writes_through_args(arena_t *arena, const ir_fn_t *fn, const uint32_t *defs,
                                 const smt_origin_t *slots, uint32_t arg_start,
                                 uint32_t arg_count, const smt_write_array_t *src,
                                 smt_write_array_t *out) {
    size_t n = src->len;
    for (size_t i = 0; i < n; i++) {
        smt_write_t w = src->items[i];
        smt_origin_t o = {.kind = SMT_ORG_ANY};
        if (!w.any && w.param < arg_count) {
            o = smt_origin(fn, defs, slots, fn->args.items[arg_start + w.param]);
            for (uint32_t p = 0; p < w.path_len && o.kind == SMT_ORG_ROOT; p++) {
                if (o.path_len >= SMT_MAX_PATH) {
                    o.kind = SMT_ORG_ANY;
                } else {
                    o.path[o.path_len++] = w.path[p];
                }
            }
        }
        if (!add_at_ex(arena, out, o, w.elem, w.is_map, w.len)) {
            return false;
        }
    }
    return true;
}

/*
 * Computes the lexical join-frame nesting depth at the entry of each reachable
 * block of `fn` (0 at block 0; `IR_JOIN_FRAME_ENTER` increments, `EXIT` decrements).
 */
uint32_t *smt_block_frame_depths(arena_t *arena, const ir_fn_t *fn) {
    uint32_t nb = (uint32_t)fn->blocks.len;
    uint32_t *depth = arena_alloc(arena, ((size_t)nb + 1) * sizeof *depth);
    bool *seen = arena_alloc_zeroed(arena, (size_t)nb + 1);
    uint32_t *work = arena_alloc(arena, ((size_t)nb + 1) * sizeof *work);
    if (depth == nullptr || seen == nullptr || work == nullptr) {
        return nullptr;
    }
    memset(depth, 0, ((size_t)nb + 1) * sizeof *depth);
    if (nb == 0) {
        return depth;
    }
    seen[0] = true;
    uint32_t top = 0;
    work[top++] = 0;
    while (top > 0) {
        uint32_t b = work[--top];
        const ir_block_t *blk = &fn->blocks.items[b];
        uint32_t d = depth[b];
        for (uint32_t k = 0; k < blk->inst_count; k++) {
            const ir_inst_t *in = &fn->insts.items[blk->first_inst + k];
            if (in->op == IR_JOIN_FRAME_ENTER) {
                d++;
            } else if (in->op == IR_JOIN_FRAME_EXIT && d > 0) {
                d--;
            }
        }
        const ir_term_t *t = &blk->term;
        if ((t->kind == IR_TERM_BR || t->kind == IR_TERM_COND_BR) && t->target < nb &&
            !seen[t->target]) {
            seen[t->target] = true;
            depth[t->target] = d;
            work[top++] = t->target;
        }
        if (t->kind == IR_TERM_COND_BR && t->else_bb < nb && !seen[t->else_bb]) {
            seen[t->else_bb] = true;
            depth[t->else_bb] = d;
            work[top++] = t->else_bb;
        }
    }
    return depth;
}

static bool block_in_set(const uint64_t *set, uint32_t b) {
    return (set[b / 64] >> (b % 64) & 1) != 0;
}

/*
 * If `val` (produced at `start_inst` in `start_block`) is immediately stored
 * into a slot (ignoring RC retain/release instructions) that is never written
 * anywhere else in `fn`, returns that slot index; otherwise UINT32_MAX.
 */
uint32_t smt_single_def_slot(const ir_fn_t *fn, uint32_t start_block, uint32_t start_inst,
                             ir_val_t val) {
    if (val == IR_VAL_NONE || start_block >= fn->blocks.len) {
        return UINT32_MAX;
    }
    const ir_block_t *sb = &fn->blocks.items[start_block];
    uint32_t end = sb->first_inst + sb->inst_count;
    for (uint32_t idx = start_inst + 1; idx < end; idx++) {
        const ir_inst_t *nxt = &fn->insts.items[idx];
        if (nxt->op == IR_RETAIN || nxt->op == IR_RELEASE || nxt->op == IR_RELEASE_SLOT) {
            continue;
        }
        if (nxt->op == IR_STORE_SLOT && nxt->slot_op.val == val) {
            uint32_t cand = nxt->slot_op.slot;
            for (size_t i = 0; i < fn->insts.len; i++) {
                if (i == idx) {
                    continue;
                }
                const ir_inst_t *in = &fn->insts.items[i];
                if ((in->op == IR_STORE_SLOT && in->slot_op.slot == cand) ||
                    (in->op == IR_FIELD_SET && in->field_set.slot == cand)) {
                    return UINT32_MAX;
                }
            }
            return cand;
        }
        break;
    }
    return UINT32_MAX;
}

bool smt_val_is_handle(const ir_fn_t *fn, const uint32_t *defs, ir_val_t hv, ir_val_t spawn_val,
                       uint32_t h_slot) {
    if (spawn_val == IR_VAL_NONE) {
        return false;
    }
    if (hv == spawn_val) {
        return true;
    }
    if (h_slot != UINT32_MAX && hv < fn->nvalues && defs[hv] != UINT32_MAX) {
        const ir_inst_t *d = &fn->insts.items[defs[hv]];
        return d->op == IR_LOAD_SLOT && d->slot_op.slot == h_slot;
    }
    return false;
}

/*
 * True when `IR_SPAWN` at `(start_block, start_inst)` can leave the function
 * (when `loop_body == NULL`) or leave the loop iteration via back-edge, exit,
 * or return (when `loop_body != NULL`) without first hitting an `IR_JOIN` on
 * its handle value or single-assignment handle slot.
 */
bool smt_spawn_escapes(arena_t *arena, const ir_fn_t *fn, const uint32_t *defs,
                       const uint64_t *loop_body, uint32_t loop_header, uint32_t start_block,
                       uint32_t start_inst) {
    uint32_t nb = (uint32_t)fn->blocks.len;
    ir_val_t spawn_val = fn->insts.items[start_inst].result;
    uint32_t h_slot = smt_single_def_slot(fn, start_block, start_inst, spawn_val);
    bool *vis = arena_alloc_zeroed(arena, (size_t)nb + 1);
    uint32_t *work = arena_alloc(arena, ((size_t)nb + 1) * sizeof *work);
    if (vis == nullptr || work == nullptr) {
        return true;
    }
    uint32_t top = 0;
    bool first = true;
    uint32_t cur_b = start_block;
    for (;;) {
        const ir_block_t *blk = &fn->blocks.items[cur_b];
        uint32_t from = first ? start_inst + 1 : blk->first_inst;
        uint32_t end = blk->first_inst + blk->inst_count;
        first = false;
        bool joined = false;
        for (uint32_t idx = from; idx < end; idx++) {
            const ir_inst_t *in = &fn->insts.items[idx];
            if (in->op == IR_JOIN &&
                smt_val_is_handle(fn, defs, in->unop.operand, spawn_val, h_slot)) {
                joined = true;
                break;
            }
        }
        if (!joined) {
            const ir_term_t *t = &blk->term;
            if (t->kind == IR_TERM_RET) {
                return true;
            }
            uint32_t succs[2] = {
                (t->kind == IR_TERM_BR || t->kind == IR_TERM_COND_BR) ? t->target : UINT32_MAX,
                t->kind == IR_TERM_COND_BR ? t->else_bb : UINT32_MAX,
            };
            for (int si = 0; si < 2; si++) {
                uint32_t s = succs[si];
                if (s >= nb) {
                    continue;
                }
                if (loop_body != nullptr && (s == loop_header || !block_in_set(loop_body, s))) {
                    return true;
                }
                if (!vis[s]) {
                    vis[s] = true;
                    work[top++] = s;
                }
            }
        }
        if (top == 0) {
            break;
        }
        cur_b = work[--top];
    }
    return false;
}

/*
 * True when `fn` returns a task handle that is its sole escaping background
 * spawn (no loops, no indirect calls, no other escaping spawns or calls that
 * leak spawns, and every return path passes through that sole producer and
 * returns its handle).
 */
static bool fn_returns_only_spawn(const smt_program_t *prog, const ir_fn_t *fn,
                                  const uint32_t *defs, const uint32_t *fdepths) {
    const ir_module_t *mod = prog->mod;
    const smt_fx_t *fx = &prog->fx[fn->id];
    if (fn->is_task || fx->recursive || fx->indirect || fn->loops.len > 0 ||
        !type_is_task(mod->types, fn->return_type)) {
        return false;
    }
    size_t nfns = mod->fns.len;
    uint32_t sole_block = UINT32_MAX;
    uint32_t sole_inst = UINT32_MAX;
    ir_val_t sole_val = IR_VAL_NONE;
    for (uint32_t b = 0; b < fn->blocks.len; b++) {
        const ir_block_t *blk = &fn->blocks.items[b];
        uint32_t fdepth = fdepths[b];
        for (uint32_t k = 0; k < blk->inst_count; k++) {
            uint32_t idx = blk->first_inst + k;
            const ir_inst_t *in = &fn->insts.items[idx];
            if (in->op == IR_JOIN_FRAME_ENTER) {
                fdepth++;
            } else if (in->op == IR_JOIN_FRAME_EXIT && fdepth > 0) {
                fdepth--;
            }
            if (fdepth != 0) {
                continue;
            }
            if (in->op == IR_CALL_INDIRECT) {
                return false;
            }
            if (in->op == IR_SPAWN && in->spawn.target < nfns) {
                if (!smt_spawn_escapes(prog->arena, fn, defs, nullptr, UINT32_MAX, b, idx)) {
                    continue;
                }
                if (sole_inst != UINT32_MAX) {
                    return false;
                }
                sole_block = b;
                sole_inst = idx;
                sole_val = in->result;
            } else if (in->op == IR_CALL && in->call.target < nfns) {
                const smt_fx_t *callee = &prog->fx[in->call.target];
                if (callee->spawn_writes.len == 0 && !callee->returns_only_spawn) {
                    continue;
                }
                if (!callee->returns_only_spawn || sole_inst != UINT32_MAX) {
                    return false;
                }
                sole_block = b;
                sole_inst = idx;
                sole_val = in->result;
            }
        }
    }
    if (sole_inst == UINT32_MAX || sole_val == IR_VAL_NONE) {
        return false;
    }
    uint32_t h_slot = smt_single_def_slot(fn, sole_block, sole_inst, sole_val);
    uint32_t nb = (uint32_t)fn->blocks.len;
    bool *vis = arena_alloc_zeroed(prog->arena, (size_t)nb + 1);
    uint32_t *work = arena_alloc(prog->arena, ((size_t)nb + 1) * sizeof *work);
    if (vis == nullptr || work == nullptr) {
        return false;
    }
    /* Verify no return is reachable without executing `sole_block`. */
    uint32_t top = 0;
    if (nb > 0 && sole_block != 0) {
        vis[0] = true;
        work[top++] = 0;
    }
    while (top > 0) {
        uint32_t b = work[--top];
        const ir_term_t *t = &fn->blocks.items[b].term;
        if (t->kind == IR_TERM_RET) {
            return false;
        }
        uint32_t succs[2] = {
            (t->kind == IR_TERM_BR || t->kind == IR_TERM_COND_BR) ? t->target : UINT32_MAX,
            t->kind == IR_TERM_COND_BR ? t->else_bb : UINT32_MAX,
        };
        for (int si = 0; si < 2; si++) {
            uint32_t s = succs[si];
            if (s < nb && s != sole_block && !vis[s]) {
                vis[s] = true;
                work[top++] = s;
            }
        }
    }
    /* Verify every return in `fn` returns that exact handle. */
    bool has_ret = false;
    for (uint32_t b = 0; b < nb; b++) {
        const ir_term_t *t = &fn->blocks.items[b].term;
        if (t->kind != IR_TERM_RET) {
            continue;
        }
        has_ret = true;
        if (!smt_val_is_handle(fn, defs, t->ret_val, sole_val, h_slot)) {
            return false;
        }
    }
    return has_ret;
}

bool smt_analyze_effects(smt_program_t *prog) {
    const ir_module_t *mod = prog->mod;
    size_t nfns = mod->fns.len;
    bool *seen = arena_alloc(prog->arena, (nfns + 1) * sizeof *seen);
    uint32_t **defs = arena_alloc(prog->arena, (nfns + 1) * sizeof *defs);
    smt_origin_t **slots = arena_alloc(prog->arena, (nfns + 1) * sizeof *slots);
    uint32_t **frame_depths = arena_alloc(prog->arena, (nfns + 1) * sizeof *frame_depths);
    if (seen == nullptr || defs == nullptr || slots == nullptr || frame_depths == nullptr) {
        return false;
    }
    for (uint32_t i = 0; i < nfns; i++) {
        const ir_fn_t *fn = &mod->fns.items[i];
        defs[i] = smt_defs(prog->arena, fn);
        slots[i] = defs[i] != nullptr ? summary_slots(prog, fn, defs[i]) : nullptr;
        frame_depths[i] = smt_block_frame_depths(prog->arena, fn);
        if (slots[i] == nullptr || frame_depths[i] == nullptr) {
            return false;
        }
        memset(seen, 0, nfns * sizeof *seen);
        reach(mod, i, seen);
        prog->fx[i].recursive = seen[i];
    }
    for (bool changed = true; changed;) {
        changed = false;
        for (uint32_t i = 0; i < nfns; i++) {
            const ir_fn_t *fn = &mod->fns.items[i];
            smt_fx_t *fx = &prog->fx[i];
            smt_fx_t old = *fx;
            size_t old_writes = fx->writes.len;
            size_t old_spawn_writes = fx->spawn_writes.len;
            for (uint32_t b = 0; b < fn->blocks.len; b++) {
                const ir_block_t *blk = &fn->blocks.items[b];
                uint32_t fdepth = frame_depths[i][b];
                for (uint32_t k = 0; k < blk->inst_count; k++) {
                    uint32_t idx = blk->first_inst + k;
                    const ir_inst_t *in = &fn->insts.items[idx];
                    if (in->op == IR_JOIN_FRAME_ENTER) {
                        fdepth++;
                    } else if (in->op == IR_JOIN_FRAME_EXIT && fdepth > 0) {
                        fdepth--;
                    }
                    if (!smt_inst_writes(prog, fn, defs[i], slots[i], in, &fx->writes)) {
                        return false;
                    }
                    fx->reads_len = fx->reads_len || reads_list_len(in);
                    fx->reads_data = fx->reads_data || reads_list_data(mod, in);
                    fx->reads_heap = fx->reads_len || fx->reads_data;
                    fx->nondet = fx->nondet || in->op == IR_NOW_MS || in->op == IR_RTCALL ||
                                 in->op == IR_CALL_INDIRECT || in->op == IR_SPAWN ||
                                 in->op == IR_JOIN || in->op == IR_JOIN_FRAME_EXIT;
                    fx->indirect = fx->indirect || in->op == IR_CALL_INDIRECT;
                    if (in->op == IR_CALL && in->call.target < nfns) {
                        const smt_fx_t *callee = &prog->fx[in->call.target];
                        fx->reads_len = fx->reads_len || callee->reads_len;
                        fx->reads_data = fx->reads_data || callee->reads_data;
                        fx->reads_heap = fx->reads_len || fx->reads_data;
                        fx->nondet = fx->nondet || callee->nondet;
                        fx->indirect = fx->indirect || callee->indirect;
                        if (fdepth == 0 && !fn->is_task &&
                            !smt_map_writes_through_args(prog->arena, fn, defs[i], slots[i],
                                                         in->call.arg_start, in->call.arg_count,
                                                         &callee->spawn_writes,
                                                         &fx->spawn_writes)) {
                            return false;
                        }
                    } else if (in->op == IR_SPAWN && in->spawn.target < nfns) {
                        const smt_fx_t *callee = &prog->fx[in->spawn.target];
                        fx->reads_len = fx->reads_len || callee->reads_len;
                        fx->reads_data = fx->reads_data || callee->reads_data;
                        fx->reads_heap = fx->reads_len || fx->reads_data;
                        fx->nondet = true;
                        fx->indirect = fx->indirect || callee->indirect;
                        if (fdepth == 0 && !fn->is_task &&
                            smt_spawn_escapes(prog->arena, fn, defs[i], nullptr, UINT32_MAX, b,
                                              idx) &&
                            !smt_map_writes_through_args(prog->arena, fn, defs[i], slots[i],
                                                         in->spawn.arg_start, in->spawn.arg_count,
                                                         &callee->writes, &fx->spawn_writes)) {
                            return false;
                        }
                    } else if (in->op == IR_CALL_INDIRECT && fdepth == 0 && !fn->is_task) {
                        for (uint32_t l = 0; l < prog->nlists; l++) {
                            smt_write_t w = {.elem = prog->lists[l], .len = true, .any = true};
                            if (!smt_add_write(prog->arena, &fx->spawn_writes, w)) {
                                return false;
                            }
                        }
                        for (uint32_t m = 0; m < prog->nmaps; m++) {
                            smt_write_t w = {
                                .elem = prog->maps[m], .is_map = true, .len = true, .any = true};
                            if (!smt_add_write(prog->arena, &fx->spawn_writes, w)) {
                                return false;
                            }
                        }
                    }
                }
            }
            fx->returns_only_spawn = fn_returns_only_spawn(prog, fn, defs[i], frame_depths[i]);
            changed = changed || fx->writes.len != old_writes ||
                      fx->spawn_writes.len != old_spawn_writes ||
                      fx->reads_len != old.reads_len || fx->reads_data != old.reads_data ||
                      fx->reads_heap != old.reads_heap ||
                      fx->returns_only_spawn != old.returns_only_spawn ||
                      fx->nondet != old.nondet || fx->indirect != old.indirect;
        }
    }
    return true;
}

/* ---- Lists no one else has ---- */

static bool any_held(const ir_fn_t *fn, const bool *held, uint32_t start, uint32_t count) {
    for (uint32_t i = 0; i < count; i++) {
        ir_val_t v = fn->args.items[start + i];
        if (v < fn->nvalues && held[v]) {
            return true;
        }
    }
    return false;
}

/* True unless `in` surely leaves the list in `held` where it was. */
static bool shares(const ir_fn_t *fn, const bool *held, const ir_inst_t *in) {
#define HELD(v) ((v) < fn->nvalues && held[v])
    switch (in->op) {
    /* These read values, keep none and return none of them. */
    case IR_CONST_INT:
    case IR_CONST_FLOAT:
    case IR_CONST_BOOL:
    case IR_CONST_STR:
    case IR_CONST_UNIT:
    case IR_CONST_FN:
    case IR_LIST_LEN:
    case IR_LIST_GET:
    case IR_LIST_RESERVE:
    case IR_MAP_LEN:
    case IR_MAP_GET:
    case IR_MAP_HAS:
    case IR_MAP_REMOVE:
    case IR_MAP_HASH_KEY:
    case IR_MAP_BUCKET_INDEX:
    case IR_STR_BUILD:
    case IR_STR_LEN:
    case IR_STR_GET:
    case IR_STR_SLICE:
    case IR_STR_CASE:
    case IR_STR_REPEAT:
    case IR_STR_JOIN:
    case IR_STR_PARSE_INT:
    case IR_STR_PARSE_FLOAT:
    case IR_FIELD_GET:
    case IR_TUPLE_GET:
    case IR_BINOP:
    case IR_UNOP:
    case IR_UNION_TAG:
    case IR_PRINT:
    case IR_SLEEP_MS:
    case IR_NOW_MS:
    case IR_RTCALL:
    case IR_SCOPE_ENTER:
    case IR_SCOPE_EXIT:
    case IR_REGION_ENTER:
    case IR_REGION_EXIT:
    case IR_RETAIN:
    case IR_RELEASE:
    case IR_RELEASE_SLOT:
    case IR_JOIN:
    case IR_JOIN_FRAME_ENTER:
    case IR_JOIN_FRAME_EXIT:
    case IR_CHECK:
    /* These move or project it between variables, which is followed. */
    case IR_LOAD_SLOT:
    case IR_STORE_SLOT:
    case IR_UNION_UNWRAP:
        return false;
    case IR_MAP_SEED:
        return HELD(in->map_op.map);
    case IR_MAP_PUT:
        return HELD(in->map_op.key) || HELD(in->map_op.val);
    case IR_MAP_KEYS:
    case IR_MAP_VALUES:
    case IR_MAP_ENTRIES:
        return HELD(in->map_op.map);
    case IR_CAST:
    case IR_UNION_WRAP:
        return HELD(in->op == IR_CAST ? in->unop.operand : in->union_op.operand);
    case IR_LIST_SET:
        return HELD(in->list_set.val);
    case IR_LIST_PUSH:
        return HELD(in->binop.rhs);
    case IR_FIELD_SET:
        return HELD(in->field_set.val);
    case IR_LIST_NEW:
        return any_held(fn, held, in->list_new.arg_start, in->list_new.arg_count);
    case IR_MAP_NEW:
        return false;
    case IR_STRUCT_INIT:
    case IR_TUPLE_INIT:
        return any_held(fn, held, in->struct_init.arg_start, in->struct_init.arg_count);
    case IR_CALL:
        return (in->call.env != IR_VAL_NONE && HELD(in->call.env)) ||
               any_held(fn, held, in->call.arg_start, in->call.arg_count);
    case IR_CLOSURE_NEW:
        return any_held(fn, held, in->closure_new.arg_start, in->closure_new.arg_count);
    case IR_SPAWN:
        return any_held(fn, held, in->spawn.arg_start, in->spawn.arg_count);
    case IR_CALL_INDIRECT:
        return HELD(in->call_indirect.callee) ||
               any_held(fn, held, in->call_indirect.arg_start, in->call_indirect.arg_count);
    default:
        return true;
    }
#undef HELD
}

/* Marks the blocks that can run before block `to`, itself only in a loop. */
static bool mark_before(arena_t *arena, const ir_fn_t *fn, uint32_t to, bool *before) {
    uint32_t n = (uint32_t)fn->blocks.len;
    uint32_t *work = arena_alloc(arena, ((size_t)n + 1) * sizeof *work);
    if (work == nullptr) {
        return false;
    }
    uint32_t len = 0;
    work[len++] = to;
    while (len > 0) {
        uint32_t b = work[--len];
        for (uint32_t p = 0; p < n; p++) {
            const ir_term_t *t = &fn->blocks.items[p].term;
            bool jumps = (t->kind == IR_TERM_BR && t->target == b) ||
                         (t->kind == IR_TERM_COND_BR && (t->target == b || t->else_bb == b));
            if (jumps && !before[p]) {
                before[p] = true;
                work[len++] = p;
            }
        }
    }
    return true;
}

static bool carries_list(const ir_module_t *mod, type_id_t type) {
    return smt_type_has_heap(mod, type) || smt_type_has_fn(mod, type);
}

static bool private_from_seed(arena_t *arena, const ir_module_t *mod, const ir_fn_t *fn,
                              bool *held, bool *slots, uint32_t call) {
    bool *before = arena_alloc_zeroed(arena, fn->blocks.len + 1);
    if (before == nullptr) {
        return false;
    }
    /* Every value and variable that may hold the list, wherever it is so. */
    for (bool changed = true; changed;) {
        changed = false;
        for (size_t i = 0; i < fn->insts.len; i++) {
            const ir_inst_t *in = &fn->insts.items[i];
            if (in->op == IR_STORE_SLOT && in->slot_op.val < fn->nvalues &&
                held[in->slot_op.val] && !slots[in->slot_op.slot]) {
                changed = slots[in->slot_op.slot] = true;
            } else if (in->op == IR_LOAD_SLOT && slots[in->slot_op.slot] &&
                       in->result < fn->nvalues && !held[in->result]) {
                changed = held[in->result] = true;
            } else if ((in->op == IR_FIELD_GET || in->op == IR_TUPLE_GET) &&
                       in->field_get.base < fn->nvalues &&
                       held[in->field_get.base] && in->result < fn->nvalues &&
                       !held[in->result] && carries_list(mod, in->type)) {
                changed = held[in->result] = true;
            } else if (in->op == IR_LIST_GET && in->binop.lhs < fn->nvalues &&
                       held[in->binop.lhs] && in->result < fn->nvalues && !held[in->result] &&
                       carries_list(mod, in->type)) {
                changed = held[in->result] = true;
            } else if ((in->op == IR_MAP_GET || in->op == IR_MAP_REMOVE ||
                        in->op == IR_MAP_PUT || in->op == IR_MAP_SEED) &&
                       in->map_op.map < fn->nvalues && held[in->map_op.map] &&
                       in->result < fn->nvalues && !held[in->result] &&
                       carries_list(mod, in->type)) {
                changed = held[in->result] = true;
            } else if (in->op == IR_UNION_UNWRAP && in->union_op.operand < fn->nvalues &&
                       held[in->union_op.operand] && in->result < fn->nvalues &&
                       !held[in->result] && carries_list(mod, in->type)) {
                changed = held[in->result] = true;
            }
        }
    }
    uint32_t at = UINT32_MAX;
    for (uint32_t b = 0; b < fn->blocks.len; b++) {
        const ir_block_t *blk = &fn->blocks.items[b];
        at = call >= blk->first_inst && call - blk->first_inst < blk->inst_count ? b : at;
    }
    if (at == UINT32_MAX || !mark_before(arena, fn, at, before)) {
        return false;
    }
    /* The call itself counts: what it is given it can return. */
    for (uint32_t b = 0; b < fn->blocks.len; b++) {
        const ir_block_t *blk = &fn->blocks.items[b];
        for (uint32_t i = blk->first_inst; i < blk->first_inst + blk->inst_count; i++) {
            if ((before[b] || (b == at && i <= call)) &&
                shares(fn, held, &fn->insts.items[i])) {
                return false;
            }
        }
    }
    return true;
}

bool smt_is_private(arena_t *arena, const ir_module_t *mod, const ir_fn_t *fn, uint32_t made,
                    uint32_t call) {
    bool *held = arena_alloc_zeroed(arena, (size_t)fn->nvalues + 1);
    bool *slots = arena_alloc_zeroed(arena, fn->slots.len + 1);
    if (held == nullptr || slots == nullptr || made >= fn->insts.len ||
        fn->insts.items[made].result >= fn->nvalues) {
        return false;
    }
    held[fn->insts.items[made].result] = true;
    return private_from_seed(arena, mod, fn, held, slots, call);
}

bool smt_params_private(arena_t *arena, const ir_module_t *mod, const ir_fn_t *fn,
                        type_id_t list_type, uint32_t call) {
    bool *held = arena_alloc_zeroed(arena, (size_t)fn->nvalues + 1);
    bool *slots = arena_alloc_zeroed(arena, fn->slots.len + 1);
    if (held == nullptr || slots == nullptr) {
        return false;
    }
    for (uint32_t i = 0; i < fn->nparams; i++) {
        uint32_t slot = fn->params[i];
        type_id_t pt = fn->slots.items[slot].type;
        if (smt_type_has_list_of(mod, pt, list_type) || smt_type_has_fn(mod, pt)) {
            slots[slot] = true;
        }
    }
    return private_from_seed(arena, mod, fn, held, slots, call);
}
