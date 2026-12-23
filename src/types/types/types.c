/*
 * types/types/types.c - Type interning table, predicates, and display names.
 */

#include "types/types.h"

#include <stdio.h>
#include <string.h>


#include <float.h>
#include <inttypes.h>
#include <math.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

/* Bytes in one interning key. */
constexpr size_t TYPE_KEY_LEN = 8;

/* Writes the canonical key of `type` into `key`. See the file comment. */
static void type_key(type_t type, char key[TYPE_KEY_LEN]) {
    key[0] = (char)type.kind;
    key[1] = (char)(type.is_signed ? 1 : 0);
    key[2] = (char)type.bits;
    key[3] = 0;
    for (int i = 0; i < 4; i++) {
        key[4 + i] = (char)((type.fn_node >> (8 * i)) & 0xFFu);
    }
}

/* Canonicalizes unused fields so equal types share one key. */
static type_t canonical_type(type_t type) {
    if (type.kind != TYPE_KIND_INT) {
        type.is_signed = false;
    }
    if (type.kind != TYPE_KIND_INT && type.kind != TYPE_KIND_FLOAT) {
        type.bits = 0;
    }
    if (type.kind != TYPE_KIND_FN && type.kind != TYPE_KIND_SHAPE &&
        type.kind != TYPE_KIND_LIST && type.kind != TYPE_KIND_MAP &&
        type.kind != TYPE_KIND_TUPLE &&
        type.kind != TYPE_KIND_OPTION &&
        type.kind != TYPE_KIND_CLOSURE &&
        type.kind != TYPE_KIND_FN_PENDING &&
        type.kind != TYPE_KIND_MAP_PENDING &&
        type.kind != TYPE_KIND_RESULT &&
        type.kind != TYPE_KIND_UNION && type.kind != TYPE_KIND_TASK) {
        type.fn_node = NODE_NONE;
    }
    return type;
}

type_id_t type_intern(type_table_t *table, type_t type) {
    if (table == nullptr || table->arena == nullptr) {
        return TYPE_NONE;
    }
    if ((type.kind == TYPE_KIND_FN && type.fn_node == NODE_NONE) ||
        (type.kind == TYPE_KIND_SHAPE && type.shape_id == UINT32_MAX) ||
        (type.kind == TYPE_KIND_LIST && type.elem_type == TYPE_NONE) ||
        (type.kind == TYPE_KIND_MAP && type.map_id == UINT32_MAX) ||
        (type.kind == TYPE_KIND_TUPLE && type.tuple_id == UINT32_MAX) ||
        (type.kind == TYPE_KIND_OPTION && type.elem_type == TYPE_NONE) ||
        (type.kind == TYPE_KIND_CLOSURE && type.closure_id == UINT32_MAX) ||
        (type.kind == TYPE_KIND_FN_PENDING && type.pending_id == UINT32_MAX) ||
        (type.kind == TYPE_KIND_MAP_PENDING && type.pending_id == UINT32_MAX) ||
        (type.kind == TYPE_KIND_RESULT && type.result_id == UINT32_MAX) ||
        (type.kind == TYPE_KIND_UNION && type.union_id == UINT32_MAX) ||
        (type.kind == TYPE_KIND_TASK && type.task_id == UINT32_MAX)) {
        return TYPE_NONE;
    }
    type = canonical_type(type);
    char key[TYPE_KEY_LEN];
    type_key(type, key);
    str_t slice = {.ptr = key, .len = TYPE_KEY_LEN};
    void *found = nullptr;
    if (map_lookup(&table->index, slice, &found)) {
        return (type_id_t)(uintptr_t)found;
    }
    if (table->types.len >= (size_t)TYPE_NONE) {
        return TYPE_NONE;
    }
    type_id_t id = (type_id_t)table->types.len;
    if (!array_push(table->arena, &table->types, type)) {
        return TYPE_NONE;
    }
    if (!map_put(&table->index, slice, (void *)(uintptr_t)id)) {
        /* Keep the table consistent: an id that is not indexed is dropped. */
        table->types.len--;
        return TYPE_NONE;
    }
    return id;
}

bool type_table_init(type_table_t *table, arena_t *arena) {
    if (table == nullptr || arena == nullptr) {
        return false;
    }
    *table = (type_table_t){.arena = arena};
    map_init(&table->index, arena);

    /* Interned in id order; the static_asserts below pin the order. */
    static const type_t fixed[] = {
        {.kind = TYPE_KIND_ERROR, .fn_node = NODE_NONE},
        {.kind = TYPE_KIND_UNKNOWN, .fn_node = NODE_NONE},
        {.kind = TYPE_KIND_UNIT, .fn_node = NODE_NONE},
        {.kind = TYPE_KIND_BOOL, .fn_node = NODE_NONE},
        {.kind = TYPE_KIND_INT, .is_signed = true, .bits = 8, .fn_node = NODE_NONE},
        {.kind = TYPE_KIND_INT, .is_signed = true, .bits = 16, .fn_node = NODE_NONE},
        {.kind = TYPE_KIND_INT, .is_signed = true, .bits = 32, .fn_node = NODE_NONE},
        {.kind = TYPE_KIND_INT, .is_signed = true, .bits = 64, .fn_node = NODE_NONE},
        {.kind = TYPE_KIND_INT, .bits = 8, .fn_node = NODE_NONE},
        {.kind = TYPE_KIND_INT, .bits = 16, .fn_node = NODE_NONE},
        {.kind = TYPE_KIND_INT, .bits = 32, .fn_node = NODE_NONE},
        {.kind = TYPE_KIND_INT, .bits = 64, .fn_node = NODE_NONE},
        {.kind = TYPE_KIND_FLOAT, .bits = 32, .fn_node = NODE_NONE},
        {.kind = TYPE_KIND_FLOAT, .bits = 64, .fn_node = NODE_NONE},
        {.kind = TYPE_KIND_STR, .fn_node = NODE_NONE},
        {.kind = TYPE_KIND_NEVER, .fn_node = NODE_NONE},
        {.kind = TYPE_KIND_BYTES, .fn_node = NODE_NONE},
        {.kind = TYPE_KIND_LOCATOR, .fn_node = NODE_NONE},
        {.kind = TYPE_KIND_DURATION, .fn_node = NODE_NONE},
    };
    static_assert(sizeof fixed / sizeof fixed[0] == TYPE_FIRST_FN,
                  "every fixed type id needs an entry");
    for (size_t i = 0; i < sizeof fixed / sizeof fixed[0]; i++) {
        if (type_intern(table, fixed[i]) != (type_id_t)i) {
            return false;
        }
    }
    return true;
}

type_id_t type_fn(type_table_t *table, node_id_t fn_node) {
    return type_intern(table, (type_t){.kind = TYPE_KIND_FN, .fn_node = fn_node});
}

type_id_t type_shape(type_table_t *table, uint32_t shape_id) {
    return type_intern(table, (type_t){.kind = TYPE_KIND_SHAPE, .shape_id = shape_id});
}

type_id_t type_list(type_table_t *table, type_id_t elem) {
    if (elem == TYPE_NONE || elem == TYPE_UNIT || elem == TYPE_NEVER ||
        type_is_sentinel(elem)) {
        return TYPE_NONE;
    }
    return type_intern(table, (type_t){.kind = TYPE_KIND_LIST, .elem_type = elem});
}

type_id_t type_tuple(type_table_t *table, const type_id_t *elems, uint32_t nelems) {
    if (table == nullptr || table->arena == nullptr || elems == nullptr || nelems < 2) {
        return TYPE_NONE;
    }
    for (uint32_t i = 0; i < nelems; i++) {
        if (elems[i] == TYPE_NONE || elems[i] == TYPE_UNIT || elems[i] == TYPE_NEVER ||
            type_is_sentinel(elems[i])) {
            return TYPE_NONE;
        }
    }
    for (size_t i = 0; i < table->tuples.len; i++) {
        const tuple_sig_t *ts = &table->tuples.items[i];
        if (ts->nelems != nelems) {
            continue;
        }
        bool match = true;
        for (uint32_t e = 0; e < nelems; e++) {
            if (ts->elems[e] != elems[e]) {
                match = false;
                break;
            }
        }
        if (match) {
            return type_intern(table, (type_t){.kind = TYPE_KIND_TUPLE,
                                               .tuple_id = (uint32_t)i});
        }
    }
    type_id_t *copy = arena_alloc(table->arena, nelems * sizeof(type_id_t));
    if (copy == nullptr) {
        return TYPE_NONE;
    }
    memcpy(copy, elems, nelems * sizeof(type_id_t));
    uint32_t tid = (uint32_t)table->tuples.len;
    tuple_sig_t sig = {.elems = copy, .nelems = nelems};
    if (!array_push(table->arena, &table->tuples, sig)) {
        return TYPE_NONE;
    }
    return type_intern(table, (type_t){.kind = TYPE_KIND_TUPLE, .tuple_id = tid});
}

bool type_is_tuple(const type_table_t *table, type_id_t id) {
    const type_t *type = type_get(table, id);
    return type != nullptr && type->kind == TYPE_KIND_TUPLE;
}

const tuple_sig_t *type_tuple_sig(const type_table_t *table, type_id_t id) {
    const type_t *type = type_get(table, id);
    if (type == nullptr || type->kind != TYPE_KIND_TUPLE ||
        type->tuple_id >= table->tuples.len) {
        return nullptr;
    }
    return &table->tuples.items[type->tuple_id];
}

type_id_t type_map(type_table_t *table, type_id_t key, type_id_t val) {
    if (table == nullptr || table->arena == nullptr ||
        key == TYPE_NONE || key == TYPE_UNIT || key == TYPE_NEVER ||
        type_is_sentinel(key) ||
        val == TYPE_NONE || val == TYPE_UNIT || val == TYPE_NEVER ||
        type_is_sentinel(val)) {
        return TYPE_NONE;
    }
    for (size_t i = 0; i < table->maps.len; i++) {
        const map_sig_t *ms = &table->maps.items[i];
        if (ms->key == key && ms->val == val) {
            return type_intern(table, (type_t){.kind = TYPE_KIND_MAP, .map_id = (uint32_t)i});
        }
    }
    uint32_t mid = (uint32_t)table->maps.len;
    map_sig_t sig = {.key = key, .val = val};
    if (!array_push(table->arena, &table->maps, sig)) {
        return TYPE_NONE;
    }
    return type_intern(table, (type_t){.kind = TYPE_KIND_MAP, .map_id = mid});
}

bool type_is_map(const type_table_t *table, type_id_t id) {
    const type_t *type = type_get(table, id);
    return type != nullptr && type->kind == TYPE_KIND_MAP;
}

const map_sig_t *type_map_sig(const type_table_t *table, type_id_t id) {
    const type_t *type = type_get(table, id);
    if (type == nullptr || type->kind != TYPE_KIND_MAP || type->map_id >= table->maps.len) {
        return nullptr;
    }
    return &table->maps.items[type->map_id];
}

type_id_t type_map_pending(type_table_t *table, uint32_t group_id) {
    return type_intern(table, (type_t){.kind = TYPE_KIND_MAP_PENDING, .pending_id = group_id});
}

bool type_is_map_pending(const type_table_t *table, type_id_t id) {
    const type_t *type = type_get(table, id);
    return type != nullptr && type->kind == TYPE_KIND_MAP_PENDING;
}

uint32_t type_map_pending_id(const type_table_t *table, type_id_t id) {
    const type_t *type = type_get(table, id);
    if (type == nullptr || type->kind != TYPE_KIND_MAP_PENDING) {
        return UINT32_MAX;
    }
    return type->pending_id;
}

type_id_t type_closure(type_table_t *table, const type_id_t *params,
                       uint32_t nparams, type_id_t ret) {
    if (table == nullptr || table->arena == nullptr || ret == TYPE_NONE ||
        type_is_sentinel(ret)) {
        return TYPE_NONE;
    }
    for (uint32_t i = 0; i < nparams; i++) {
        if (params[i] == TYPE_NONE || params[i] == TYPE_UNIT ||
            type_is_sentinel(params[i])) {
            return TYPE_NONE;
        }
    }
    /* Deduplicate by structural signature before allocating a closure_sig_t. */
    for (size_t i = 0; i < table->closures.len; i++) {
        const closure_sig_t *cs = &table->closures.items[i];
        if (cs->nparams != nparams || cs->ret != ret) {
            continue;
        }
        bool match = true;
        for (uint32_t p = 0; p < nparams; p++) {
            if (cs->params[p] != params[p]) {
                match = false;
                break;
            }
        }
        if (match) {
            return type_intern(table, (type_t){.kind = TYPE_KIND_CLOSURE,
                                               .closure_id = (uint32_t)i});
        }
    }
    type_id_t *copy = nullptr;
    if (nparams > 0) {
        copy = arena_alloc(table->arena, nparams * sizeof(type_id_t));
        if (copy == nullptr) {
            return TYPE_NONE;
        }
        memcpy(copy, params, nparams * sizeof(type_id_t));
    }
    uint32_t cid = (uint32_t)table->closures.len;
    closure_sig_t sig = {.params = copy, .nparams = nparams, .ret = ret};
    if (!array_push(table->arena, &table->closures, sig)) {
        return TYPE_NONE;
    }
    return type_intern(table, (type_t){.kind = TYPE_KIND_CLOSURE, .closure_id = cid});
}

bool type_is_closure(const type_table_t *table, type_id_t id) {
    const type_t *type = type_get(table, id);
    return type != nullptr && type->kind == TYPE_KIND_CLOSURE;
}

const closure_sig_t *type_closure_sig(const type_table_t *table, type_id_t id) {
    const type_t *type = type_get(table, id);
    if (type == nullptr || type->kind != TYPE_KIND_CLOSURE ||
        type->closure_id >= table->closures.len) {
        return nullptr;
    }
    return &table->closures.items[type->closure_id];
}

type_id_t type_fn_pending(type_table_t *table, uint32_t group_id) {
    return type_intern(table, (type_t){.kind = TYPE_KIND_FN_PENDING, .pending_id = group_id});
}

bool type_is_fn_pending(const type_table_t *table, type_id_t id) {
    const type_t *type = type_get(table, id);
    return type != nullptr && type->kind == TYPE_KIND_FN_PENDING;
}

uint32_t type_fn_pending_id(const type_table_t *table, type_id_t id) {
    const type_t *type = type_get(table, id);
    if (type == nullptr || type->kind != TYPE_KIND_FN_PENDING) {
        return UINT32_MAX;
    }
    return type->pending_id;
}

type_id_t type_result(type_table_t *table, type_id_t ok, type_id_t err) {
    if (table == nullptr || table->arena == nullptr ||
        ok == TYPE_NONE || type_is_sentinel(ok) ||
        err == TYPE_NONE || type_is_sentinel(err)) {
        return TYPE_NONE;
    }
    for (size_t i = 0; i < table->results.len; i++) {
        const result_sig_t *rs = &table->results.items[i];
        if (rs->ok == ok && rs->err == err) {
            return type_intern(table, (type_t){.kind = TYPE_KIND_RESULT,
                                               .result_id = (uint32_t)i});
        }
    }
    uint32_t rid = (uint32_t)table->results.len;
    result_sig_t sig = {.ok = ok, .err = err};
    if (!array_push(table->arena, &table->results, sig)) {
        return TYPE_NONE;
    }
    return type_intern(table, (type_t){.kind = TYPE_KIND_RESULT, .result_id = rid});
}

type_id_t type_find_result(const type_table_t *table, type_id_t ok, type_id_t err) {
    if (table == nullptr) {
        return TYPE_NONE;
    }
    for (size_t i = 0; i < table->types.len; i++) {
        const type_t *t = &table->types.items[i];
        if (t->kind == TYPE_KIND_RESULT && t->result_id < table->results.len) {
            const result_sig_t *rs = &table->results.items[t->result_id];
            if (rs->ok == ok && rs->err == err) {
                return (type_id_t)i;
            }
        }
    }
    return TYPE_NONE;
}

bool type_is_result(const type_table_t *table, type_id_t id) {
    const type_t *type = type_get(table, id);
    return type != nullptr && type->kind == TYPE_KIND_RESULT;
}

const result_sig_t *type_result_sig(const type_table_t *table, type_id_t id) {
    const type_t *type = type_get(table, id);
    if (type == nullptr || type->kind != TYPE_KIND_RESULT ||
        type->result_id >= table->results.len) {
        return nullptr;
    }
    return &table->results.items[type->result_id];
}

type_id_t type_option(type_table_t *table, type_id_t elem) {
    if (table == nullptr || table->arena == nullptr ||
        elem == TYPE_NONE || elem == TYPE_UNIT || elem == TYPE_NEVER ||
        type_is_sentinel(elem)) {
        return TYPE_NONE;
    }
    return type_intern(table, (type_t){.kind = TYPE_KIND_OPTION, .elem_type = elem});
}

type_id_t type_find_option(const type_table_t *table, type_id_t elem) {
    if (table == nullptr) {
        return TYPE_NONE;
    }
    for (size_t i = 0; i < table->types.len; i++) {
        const type_t *t = &table->types.items[i];
        if (t->kind == TYPE_KIND_OPTION && t->elem_type == elem) {
            return (type_id_t)i;
        }
    }
    return TYPE_NONE;
}

bool type_is_option(const type_table_t *table, type_id_t id) {
    const type_t *type = type_get(table, id);
    return type != nullptr && type->kind == TYPE_KIND_OPTION;
}

type_id_t type_option_elem(const type_table_t *table, type_id_t id) {
    const type_t *type = type_get(table, id);
    if (type == nullptr || type->kind != TYPE_KIND_OPTION) {
        return TYPE_NONE;
    }
    return type->elem_type;
}

type_id_t type_task(type_table_t *table, type_id_t ok, type_id_t err) {
    if (table == nullptr || table->arena == nullptr ||
        ok == TYPE_NONE || type_is_sentinel(ok) ||
        err == TYPE_NONE || type_is_sentinel(err)) {
        return TYPE_NONE;
    }
    /* Ensure `result(ok, err)` is already interned for IR lowering of join/spawn wrappers. */
    if (ok != TYPE_NEVER && err != TYPE_NEVER) {
        if (type_result(table, ok, err) == TYPE_NONE) {
            return TYPE_NONE;
        }
    }
    for (size_t i = 0; i < table->tasks.len; i++) {
        const task_sig_t *ts = &table->tasks.items[i];
        if (ts->ok == ok && ts->err == err) {
            return type_intern(table, (type_t){.kind = TYPE_KIND_TASK,
                                               .task_id = (uint32_t)i});
        }
    }
    uint32_t tid = (uint32_t)table->tasks.len;
    task_sig_t sig = {.ok = ok, .err = err};
    if (!array_push(table->arena, &table->tasks, sig)) {
        return TYPE_NONE;
    }
    return type_intern(table, (type_t){.kind = TYPE_KIND_TASK, .task_id = tid});
}

bool type_is_task(const type_table_t *table, type_id_t id) {
    const type_t *type = type_get(table, id);
    return type != nullptr && type->kind == TYPE_KIND_TASK;
}

const task_sig_t *type_task_sig(const type_table_t *table, type_id_t id) {
    const type_t *type = type_get(table, id);
    if (type == nullptr || type->kind != TYPE_KIND_TASK ||
        type->task_id >= table->tasks.len) {
        return nullptr;
    }
    return &table->tasks.items[type->task_id];
}

type_id_t type_union(type_table_t *table, const type_id_t *variants, uint32_t nvariants) {
    if (table == nullptr || table->arena == nullptr || nvariants == 0) {
        return TYPE_NONE;
    }
    /* First count flattened variant entries. */
    size_t flat_cap = 0;
    for (uint32_t i = 0; i < nvariants; i++) {
        type_id_t v = variants[i];
        if (type_is_union(table, v)) {
            const union_sig_t *us = type_union_sig(table, v);
            if (us == nullptr) {
                return TYPE_NONE;
            }
            flat_cap += us->nvariants;
        } else if (v != TYPE_NONE && !type_is_sentinel(v) && !type_is_fn_pending(table, v) &&
                   !type_is_map_pending(table, v) && type_get(table, v) != nullptr) {
            flat_cap += 1;
        } else {
            return TYPE_NONE;
        }
    }
    if (flat_cap == 0) {
        return TYPE_NONE;
    }
    type_id_t stack_buf[16];
    type_id_t *flat = flat_cap <= 16 ? stack_buf
                                     : arena_alloc(table->arena, flat_cap * sizeof(type_id_t));
    if (flat == nullptr) {
        return TYPE_NONE;
    }
    size_t nflat = 0;
    for (uint32_t i = 0; i < nvariants; i++) {
        type_id_t v = variants[i];
        if (type_is_union(table, v)) {
            const union_sig_t *us = type_union_sig(table, v);
            for (uint32_t j = 0; j < us->nvariants; j++) {
                flat[nflat++] = us->variants[j];
            }
        } else {
            flat[nflat++] = v;
        }
    }
    /* Insertion sort canonically by (shape_id, type_id). */
    for (size_t i = 1; i < nflat; i++) {
        type_id_t key = flat[i];
        uint32_t key_sid = type_shape_id(table, key);
        size_t j = i;
        while (j > 0) {
            uint32_t prev_sid = type_shape_id(table, flat[j - 1]);
            if (prev_sid < key_sid || (prev_sid == key_sid && flat[j - 1] <= key)) {
                break;
            }
            flat[j] = flat[j - 1];
            j--;
        }
        flat[j] = key;
    }
    /* Deduplicate sorted entries in place. */
    uint32_t ndedup = 0;
    for (size_t i = 0; i < nflat; i++) {
        if (ndedup == 0 || flat[ndedup - 1] != flat[i]) {
            flat[ndedup++] = flat[i];
        }
    }
    if (ndedup == 1) {
        return flat[0];
    }
    /* Deduplicate against existing interned unions. */
    for (size_t i = 0; i < table->unions.len; i++) {
        const union_sig_t *us = &table->unions.items[i];
        if (us->nvariants != ndedup) {
            continue;
        }
        bool match = true;
        for (uint32_t v = 0; v < ndedup; v++) {
            if (us->variants[v] != flat[v]) {
                match = false;
                break;
            }
        }
        if (match) {
            return type_intern(table, (type_t){.kind = TYPE_KIND_UNION,
                                               .union_id = (uint32_t)i});
        }
    }
    type_id_t *copy = arena_alloc(table->arena, ndedup * sizeof(type_id_t));
    if (copy == nullptr) {
        return TYPE_NONE;
    }
    memcpy(copy, flat, ndedup * sizeof(type_id_t));
    uint32_t uid = (uint32_t)table->unions.len;
    union_sig_t sig = {.variants = copy, .nvariants = ndedup};
    if (!array_push(table->arena, &table->unions, sig)) {
        return TYPE_NONE;
    }
    return type_intern(table, (type_t){.kind = TYPE_KIND_UNION, .union_id = uid});
}

bool type_is_union(const type_table_t *table, type_id_t id) {
    const type_t *type = type_get(table, id);
    return type != nullptr && type->kind == TYPE_KIND_UNION;
}

const union_sig_t *type_union_sig(const type_table_t *table, type_id_t id) {
    const type_t *type = type_get(table, id);
    if (type == nullptr || type->kind != TYPE_KIND_UNION ||
        type->union_id >= table->unions.len) {
        return nullptr;
    }
    return &table->unions.items[type->union_id];
}

bool type_is_sum(const type_table_t *table, type_id_t id) {
    const type_t *type = type_get(table, id);
    return type != nullptr &&
           (type->kind == TYPE_KIND_RESULT || type->kind == TYPE_KIND_OPTION ||
            type->kind == TYPE_KIND_UNION);
}

uint32_t type_union_variant_index(const type_table_t *table, type_id_t union_ty,
                                  type_id_t variant_ty) {
    const union_sig_t *us = type_union_sig(table, union_ty);
    if (us == nullptr) {
        return UINT32_MAX;
    }
    for (uint32_t i = 0; i < us->nvariants; i++) {
        if (us->variants[i] == variant_ty) {
            return i;
        }
    }
    return UINT32_MAX;
}

uint32_t type_sum_variant_count(const type_table_t *table, type_id_t id) {
    const type_t *type = type_get(table, id);
    if (type == nullptr) {
        return 0;
    }
    if (type->kind == TYPE_KIND_RESULT || type->kind == TYPE_KIND_OPTION) {
        return 2;
    }
    if (type->kind == TYPE_KIND_UNION) {
        const union_sig_t *us = type_union_sig(table, id);
        return us != nullptr ? us->nvariants : 0;
    }
    return 0;
}

type_id_t type_sum_variant_type(const type_table_t *table, type_id_t id, uint32_t idx) {
    const type_t *type = type_get(table, id);
    if (type == nullptr) {
        return TYPE_NONE;
    }
    if (type->kind == TYPE_KIND_RESULT) {
        const result_sig_t *rs = type_result_sig(table, id);
        if (rs == nullptr || idx >= 2) {
            return TYPE_NONE;
        }
        return idx == 0 ? rs->ok : rs->err;
    }
    if (type->kind == TYPE_KIND_OPTION) {
        if (idx >= 2) {
            return TYPE_NONE;
        }
        return idx == 0 ? type->elem_type : TYPE_UNIT;
    }
    if (type->kind == TYPE_KIND_UNION) {
        const union_sig_t *us = type_union_sig(table, id);
        if (us == nullptr || idx >= us->nvariants) {
            return TYPE_NONE;
        }
        return us->variants[idx];
    }
    return TYPE_NONE;
}

void type_table_set_shape_names(type_table_t *table, const str_t *names, uint32_t count) {
    if (table == nullptr) {
        return;
    }
    table->shape_names = names;
    table->nshapes = count;
}

const type_t *type_get(const type_table_t *table, type_id_t id) {
    if (table == nullptr || id == TYPE_NONE || (size_t)id >= table->types.len) {
        return nullptr;
    }
    return &table->types.items[id];
}

bool type_is_shape(const type_table_t *table, type_id_t id) {
    const type_t *type = type_get(table, id);
    return type != nullptr && type->kind == TYPE_KIND_SHAPE;
}

uint32_t type_shape_id(const type_table_t *table, type_id_t id) {
    const type_t *type = type_get(table, id);
    if (type == nullptr || type->kind != TYPE_KIND_SHAPE) {
        return UINT32_MAX;
    }
    return type->shape_id;
}

bool type_is_list(const type_table_t *table, type_id_t id) {
    const type_t *type = type_get(table, id);
    return type != nullptr && type->kind == TYPE_KIND_LIST;
}

type_id_t type_list_elem(const type_table_t *table, type_id_t id) {
    const type_t *type = type_get(table, id);
    if (type == nullptr || type->kind != TYPE_KIND_LIST) {
        return TYPE_NONE;
    }
    return type->elem_type;
}

bool type_is_int(type_id_t id) {
    return id >= TYPE_I8 && id <= TYPE_UI64;
}

bool type_is_signed_int(type_id_t id) {
    return id >= TYPE_I8 && id <= TYPE_I64;
}

bool type_is_unsigned_int(type_id_t id) {
    return id >= TYPE_UI8 && id <= TYPE_UI64;
}

bool type_is_float(type_id_t id) {
    return id == TYPE_F32 || id == TYPE_F64;
}

bool type_is_numeric(type_id_t id) {
    return type_is_int(id) || type_is_float(id);
}

bool type_is_primitive(type_id_t id) {
    return type_is_numeric(id) || id == TYPE_BOOL;
}

bool type_is_sentinel(type_id_t id) {
    return id == TYPE_ERROR || id == TYPE_UNKNOWN;
}

node_id_t type_fn_node(const type_table_t *table, type_id_t id) {
    const type_t *type = type_get(table, id);
    if (type == nullptr || type->kind != TYPE_KIND_FN) {
        return NODE_NONE;
    }
    return type->fn_node;
}

type_id_t type_from_width_name(str_t name) {
    static const struct {
        const char *name;
        type_id_t id;
    } widths[] = {
        {"i8", TYPE_I8},     {"i16", TYPE_I16},   {"i32", TYPE_I32},   {"i64", TYPE_I64},
        {"ui8", TYPE_UI8},   {"ui16", TYPE_UI16}, {"ui32", TYPE_UI32}, {"ui64", TYPE_UI64},
        {"byte", TYPE_UI8},  {"f32", TYPE_F32},   {"f64", TYPE_F64},
    };
    for (size_t i = 0; i < sizeof widths / sizeof widths[0]; i++) {
        if (str_eq_cstr(name, widths[i].name)) {
            return widths[i].id;
        }
    }
    return TYPE_NONE;
}

const char *type_name(const type_table_t *table, type_id_t id, char *buf, size_t size) {
    if (buf == nullptr || size == 0) {
        return "";
    }
    static const char *const fixed[] = {
        "<error>", "<unknown>", "unit", "bool", "i8",   "i16", "i32",
        "i64",     "ui8",       "ui16", "ui32", "ui64", "f32", "f64",
        "str",     "never",     "bytes", "locator", "duration",
    };
    static_assert(sizeof fixed / sizeof fixed[0] == TYPE_FIRST_FN,
                  "every fixed type id needs a name");
    const type_t *type = type_get(table, id);
    if (id < TYPE_FIRST_FN) {
        snprintf(buf, size, "%s", fixed[id]);
    } else if (type == nullptr) {
        snprintf(buf, size, "<none>");
    } else if (type->kind == TYPE_KIND_FN) {
        snprintf(buf, size, "fn#%" PRIu32, type->fn_node);
    } else if (type->kind == TYPE_KIND_FN_PENDING) {
        snprintf(buf, size, "fn(?#%" PRIu32 ")", type->pending_id);
    } else if (type->kind == TYPE_KIND_CLOSURE) {
        const closure_sig_t *cs = type_closure_sig(table, id);
        if (cs == nullptr) {
            snprintf(buf, size, "fn(?)");
        } else {
            size_t pos = 0;
            pos += (size_t)snprintf(buf + pos, size - pos, "fn(");
            for (uint32_t p = 0; p < cs->nparams && pos + 1 < size; p++) {
                if (p > 0) {
                    pos += (size_t)snprintf(buf + pos, size - pos, ", ");
                    if (pos >= size) pos = size - 1;
                }
                char pb[32];
                type_name(table, cs->params[p], pb, sizeof pb);
                pos += (size_t)snprintf(buf + pos, size - pos, "%s", pb);
                if (pos >= size) pos = size - 1;
            }
            char rb[32];
            type_name(table, cs->ret, rb, sizeof rb);
            if (pos + 1 < size) {
                snprintf(buf + pos, size - pos, ") -> %s", rb);
            }
        }
    } else if (type->kind == TYPE_KIND_SHAPE) {
        if (table != nullptr && table->shape_names != nullptr &&
            type->shape_id < table->nshapes && table->shape_names[type->shape_id].len > 0) {
            snprintf(buf, size, "%.*s", STR_ARG(table->shape_names[type->shape_id]));
        } else {
            snprintf(buf, size, "shape#%" PRIu32, type->shape_id);
        }
    } else if (type->kind == TYPE_KIND_MAP_PENDING) {
        snprintf(buf, size, "map(<pending#%" PRIu32 ">)", type->pending_id);
    } else if (type->kind == TYPE_KIND_MAP) {
        const map_sig_t *ms = type_map_sig(table, id);
        if (ms == nullptr) {
            snprintf(buf, size, "map(?)");
        } else {
            char kb[64];
            char vb[64];
            type_name(table, ms->key, kb, sizeof kb);
            type_name(table, ms->val, vb, sizeof vb);
            snprintf(buf, size, "map(%s, %s)", kb, vb);
        }
    } else if (type->kind == TYPE_KIND_TUPLE) {
        const tuple_sig_t *ts = type_tuple_sig(table, id);
        if (ts == nullptr) {
            snprintf(buf, size, "(?)");
        } else {
            size_t pos = 0;
            pos += (size_t)snprintf(buf + pos, size - pos, "(");
            for (uint32_t i = 0; i < ts->nelems && pos + 1 < size; i++) {
                if (i > 0) {
                    pos += (size_t)snprintf(buf + pos, size - pos, ", ");
                    if (pos >= size) pos = size - 1;
                }
                char eb[64];
                type_name(table, ts->elems[i], eb, sizeof eb);
                pos += (size_t)snprintf(buf + pos, size - pos, "%s", eb);
                if (pos >= size) pos = size - 1;
            }
            if (pos + 1 < size) {
                snprintf(buf + pos, size - pos, ")");
            }
        }
    } else if (type->kind == TYPE_KIND_OPTION) {
        char eb[64];
        type_name(table, type->elem_type, eb, sizeof eb);
        snprintf(buf, size, "option(%s)", eb);
    } else if (type->kind == TYPE_KIND_RESULT) {
        const result_sig_t *rs = type_result_sig(table, id);
        if (rs == nullptr) {
            snprintf(buf, size, "result(?)");
        } else {
            char ob[128];
            char eb[128];
            type_name(table, rs->ok, ob, sizeof ob);
            type_name(table, rs->err, eb, sizeof eb);
            snprintf(buf, size, "result(%s, %s)", ob, eb);
        }
    } else if (type->kind == TYPE_KIND_TASK) {
        const task_sig_t *ts = type_task_sig(table, id);
        if (ts == nullptr) {
            snprintf(buf, size, "task(?)");
        } else {
            char ob[128];
            char eb[128];
            type_name(table, ts->ok, ob, sizeof ob);
            type_name(table, ts->err, eb, sizeof eb);
            snprintf(buf, size, "task(%s, %s)", ob, eb);
        }
    } else if (type->kind == TYPE_KIND_UNION) {
        const union_sig_t *us = type_union_sig(table, id);
        if (us == nullptr) {
            snprintf(buf, size, "union(?)");
        } else {
            size_t pos = 0;
            pos += (size_t)snprintf(buf + pos, size - pos, "union(");
            for (uint32_t v = 0; v < us->nvariants && pos + 1 < size; v++) {
                if (v >= size) break;
                if (v > 0) {
                    pos += (size_t)snprintf(buf + pos, size - pos, ", ");
                    if (pos >= size) pos = size - 1;
                }
                char vb[64];
                type_name(table, us->variants[v], vb, sizeof vb);
                pos += (size_t)snprintf(buf + pos, size - pos, "%s", vb);
                if (pos >= size) pos = size - 1;
            }
            if (pos + 1 < size) {
                snprintf(buf + pos, size - pos, ")");
            }
        }
    } else if (type->kind == TYPE_KIND_LIST) {
        size_t pos = 0;
        type_id_t cur = id;
        while (pos + 1 < size) {
            const type_t *ct = type_get(table, cur);
            if (ct == nullptr || ct->kind != TYPE_KIND_LIST) {
                break;
            }
            buf[pos++] = '[';
            cur = ct->elem_type;
        }
        size_t depth = pos;
        char inner[32];
        type_name(table, cur, inner, sizeof inner);
        size_t ilen = strlen(inner);
        if (pos + ilen >= size) {
            ilen = size - 1 - pos;
        }
        memcpy(buf + pos, inner, ilen);
        pos += ilen;
        for (size_t d = 0; d < depth && pos + 1 < size; d++) {
            buf[pos++] = ']';
        }
        buf[pos] = '\0';
    } else {
        snprintf(buf, size, "<type %" PRIu32 ">", id);
    }
    return buf;
}

/* Value of hex digit `c`, or -1 when `c` is not one. */
