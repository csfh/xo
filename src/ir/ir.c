/*
 * ir/ir.c - Core xo IR predicates and metadata accessors.
 */

#include "ir/ir.h"

type_id_t ir_field_type(const ir_module_t *mod, shape_id_t sid, uint32_t field_index) {
    if (mod == nullptr || mod->shapes == nullptr || mod->shape_field_types == nullptr ||
        sid == SHAPE_NONE || (size_t)sid >= mod->shapes->len) {
        return TYPE_NONE;
    }
    const shape_info_t *shape = &mod->shapes->items[sid];
    if (field_index >= shape->nfields || mod->shape_field_types[sid] == nullptr) {
        return TYPE_NONE;
    }
    return mod->shape_field_types[sid][field_index];
}

bool ir_type_needs_heap(const ir_module_t *mod, type_id_t tid) {
    return mod != nullptr && type_is_list(mod->types, tid);
}

static bool is_capturing_fn_type(const ir_module_t *mod, type_id_t tid) {
    node_id_t fn_node = type_fn_node(mod->types, tid);
    if (fn_node == NODE_NONE || mod->cap_fn_nodes == nullptr) {
        return false;
    }
    for (uint32_t i = 0; i < mod->n_cap_fn_nodes; i++) {
        if (mod->cap_fn_nodes[i] == fn_node) {
            return true;
        }
    }
    return false;
}

static bool rc_capable_rec(const ir_module_t *mod, type_id_t tid, uint32_t depth) {
    if (mod == nullptr || depth > 64) {
        return false;
    }
    if (type_is_str_like(tid) || type_is_list(mod->types, tid) ||
        type_is_map(mod->types, tid) ||
        type_is_closure(mod->types, tid) || type_is_task(mod->types, tid) ||
        is_capturing_fn_type(mod, tid)) {
        return true;
    }
    if (type_is_shape(mod->types, tid)) {
        shape_id_t sid = type_shape_id(mod->types, tid);
        if (mod->shapes == nullptr || sid >= mod->shapes->len) {
            return false;
        }
        const shape_info_t *sh = &mod->shapes->items[sid];
        for (uint32_t f = 0; f < sh->nfields; f++) {
            if (rc_capable_rec(mod, ir_field_type(mod, sid, f), depth + 1)) {
                return true;
            }
        }
    }
    if (type_is_option(mod->types, tid)) {
        return rc_capable_rec(mod, type_option_elem(mod->types, tid), depth + 1);
    }
    if (type_is_tuple(mod->types, tid)) {
        const tuple_sig_t *ts = type_tuple_sig(mod->types, tid);
        if (ts == nullptr) {
            return false;
        }
        for (uint32_t i = 0; i < ts->nelems; i++) {
            if (rc_capable_rec(mod, ts->elems[i], depth + 1)) {
                return true;
            }
        }
        return false;
    }
    if (type_is_result(mod->types, tid)) {
        const result_sig_t *rs = type_result_sig(mod->types, tid);
        if (rs == nullptr) {
            return false;
        }
        return rc_capable_rec(mod, rs->ok, depth + 1) ||
               rc_capable_rec(mod, rs->err, depth + 1);
    }
    if (type_is_union(mod->types, tid)) {
        const union_sig_t *us = type_union_sig(mod->types, tid);
        if (us == nullptr) {
            return false;
        }
        for (uint32_t v = 0; v < us->nvariants; v++) {
            if (rc_capable_rec(mod, us->variants[v], depth + 1)) {
                return true;
            }
        }
    }
    return false;
}

bool ir_type_is_rc_capable(const ir_module_t *mod, type_id_t tid) {
    return rc_capable_rec(mod, tid, 0);
}

bool ir_inst_allocates(const ir_inst_t *in) {
    return in != nullptr &&
           (in->op == IR_ALLOC || in->op == IR_LIST_NEW || in->op == IR_MAP_NEW ||
            in->op == IR_STR_BUILD || in->op == IR_STR_CASE || in->op == IR_STR_REPEAT ||
            in->op == IR_STR_JOIN || in->op == IR_CLOSURE_NEW);
}

ir_alloc_kind_t ir_inst_alloc_kind(const ir_inst_t *in) {
    if (in == nullptr) {
        return IR_ALLOC_NONE;
    }
    switch (in->op) {
    case IR_ALLOC:
        return in->alloc.kind;
    case IR_LIST_NEW:
        return in->list_new.kind;
    case IR_MAP_NEW:
        return in->map_new.kind;
    case IR_STR_BUILD:
        return in->str_build.kind;
    case IR_STR_CASE:
    case IR_STR_REPEAT:
    case IR_STR_JOIN:
        return in->str_alloc.kind;
    case IR_CLOSURE_NEW:
        return in->closure_new.kind;
    default:
        return IR_ALLOC_NONE;
    }
}

uint32_t ir_inst_alloc_scope(const ir_inst_t *in) {
    if (in == nullptr) {
        return UINT32_MAX;
    }
    switch (in->op) {
    case IR_ALLOC:
        return in->alloc.scope_id;
    case IR_LIST_NEW:
        return in->list_new.scope_id;
    case IR_MAP_NEW:
        return in->map_new.scope_id;
    case IR_STR_BUILD:
        return in->str_build.scope_id;
    case IR_STR_CASE:
    case IR_STR_REPEAT:
    case IR_STR_JOIN:
        return in->str_alloc.scope_id;
    case IR_CLOSURE_NEW:
        return in->closure_new.scope_id;
    default:
        return UINT32_MAX;
    }
}

void ir_inst_set_alloc(ir_inst_t *in, ir_alloc_kind_t kind, uint32_t scope_id) {
    if (in == nullptr) {
        return;
    }
    switch (in->op) {
    case IR_ALLOC:
        in->alloc.kind = kind;
        in->alloc.scope_id = scope_id;
        break;
    case IR_LIST_NEW:
        in->list_new.kind = kind;
        in->list_new.scope_id = scope_id;
        break;
    case IR_MAP_NEW:
        in->map_new.kind = kind;
        in->map_new.scope_id = scope_id;
        break;
    case IR_STR_BUILD:
        in->str_build.kind = kind;
        in->str_build.scope_id = scope_id;
        break;
    case IR_STR_CASE:
    case IR_STR_REPEAT:
    case IR_STR_JOIN:
        in->str_alloc.kind = kind;
        in->str_alloc.scope_id = scope_id;
        break;
    case IR_CLOSURE_NEW:
        in->closure_new.kind = kind;
        in->closure_new.scope_id = scope_id;
        break;
    default:
        break;
    }
}

