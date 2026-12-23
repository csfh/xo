/*
 * ir/lower/emit.c - Block, scope, slot, value, and literal IR builders.
 */

#include "ir/lower/internal.h"

#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "modules/loader.h"

/* Records the first non-OOM lowering error message into `arena`. */
[[gnu::format(printf, 2, 3)]]
void lw_fail(lower_t *l, const char *fmt, ...) {
    if (l->error != nullptr || l->oom) {
        return;
    }
    va_list args;
    va_start(args, fmt);
    va_list copy;
    va_copy(copy, args);
    int len = vsnprintf(nullptr, 0, fmt, copy);
    va_end(copy);
    if (len < 0) {
        va_end(args);
        l->error = fmt;
        return;
    }
    char *buf = arena_alloc(l->arena, (size_t)len + 1);
    if (buf == nullptr) {
        va_end(args);
        l->oom = true;
        return;
    }
    vsnprintf(buf, (size_t)len + 1, fmt, args);
    va_end(args);
    l->error = buf;
}

/* Interns decoded bytes `s` into the deduplicated module string pool. */
uint32_t lw_intern_string(lower_t *l, str_t s) {
    /* Encode empty string with a valid non-NULL pointer for map_get(). */
    str_t key = s.len == 0 ? (str_t){.ptr = "", .len = 0} : s;
    void *found = map_get(&l->mod->str_map, key);
    if (found != nullptr) {
        return (uint32_t)((uintptr_t)found - 1);
    }
    uint32_t id = (uint32_t)l->mod->strings.len;
    ir_str_t entry = {.ptr = key.ptr, .len = key.len};
    if (!array_push(l->arena, &l->mod->strings, entry)) {
        l->oom = true;
        return 0;
    }
    if (!map_put(&l->mod->str_map, key, (void *)(uintptr_t)(id + 1))) {
        l->oom = true;
        return 0;
    }
    return id;
}

/* Creates a new basic block builder and returns its provisional id. */
ir_block_id_t lw_new_block(lower_t *l, const char *label) {
    ir_block_id_t id = (ir_block_id_t)l->blocks.len;
    blk_build_t bb = {.label = label};
    if (!array_push(l->arena, &l->blocks, bb)) {
        l->oom = true;
        return 0;
    }
    return id;
}

bool lw_cur_terminated(const lower_t *l) {
    if (l->cur_bb >= l->blocks.len) {
        return true;
    }
    return l->blocks.items[l->cur_bb].has_term;
}

/*
 * Makes operand `*v` usable in the current block. Values are block-local, but
 * lowering a later operand can end the block an earlier one was computed in
 * (`f(g(x), p && q)`). Such a value is stored to a temp slot at the end of its
 * own block, whose terminator is kept apart, and loaded back here.
 */
static void carry_operand(lower_t *l, ir_val_t *v) {
    if (*v >= l->defs.len || l->defs.items[*v].bb == l->cur_bb) {
        return;
    }
    val_def_t def = l->defs.items[*v];
    ir_slot_id_t slot = lw_alloc_temp_slot(l, def.type);
    ir_block_id_t here = l->cur_bb;
    l->cur_bb = def.bb;
    lw_emit_store_slot(l, slot, *v);
    l->cur_bb = here;
    *v = lw_emit_load_slot(l, slot, def.type);
}

static void carry_args(lower_t *l, uint32_t start, uint32_t count) {
    for (uint32_t i = 0; i < count; i++) {
        /* Carrying emits no args, so the pool does not move. */
        carry_operand(l, &l->fn->args.items[start + i]);
    }
}

static void carry_operands(lower_t *l, ir_inst_t *in) {
    switch (in->op) {
    case IR_CONST_INT:
    case IR_CONST_FLOAT:
    case IR_CONST_BOOL:
    case IR_CONST_STR:
    case IR_CONST_UNIT:
    case IR_CONST_FN:
    case IR_ALLOC:
    case IR_LOAD_SLOT:
    case IR_RELEASE_SLOT:
    case IR_SCOPE_ENTER:
    case IR_SCOPE_EXIT:
    case IR_REGION_ENTER:
    case IR_REGION_EXIT:
    case IR_JOIN_FRAME_ENTER:
    case IR_JOIN_FRAME_EXIT:
    case IR_NOW_MS:
    case IR_MAP_NEW:
        break;
    case IR_UNION_WRAP:
    case IR_UNION_UNWRAP:
        carry_operand(l, &in->union_op.operand);
        break;
    case IR_UNION_TAG:
    case IR_LIST_LEN:
    case IR_STR_LEN:
    case IR_STR_PARSE_INT:
    case IR_STR_PARSE_FLOAT:
    case IR_RETAIN:
    case IR_RELEASE:
    case IR_PTR_LOAD:
    case IR_UNOP:
    case IR_CAST:
    case IR_PRINT:
    case IR_SLEEP_MS:
    case IR_JOIN:
        carry_operand(l, &in->unop.operand);
        break;
    case IR_RTCALL:
        for (uint32_t i = 0; i < in->rtcall.nargs; i++) {
            carry_operand(l, &in->rtcall.args[i]);
        }
        break;
    case IR_MAP_PUT:
    case IR_MAP_GET:
    case IR_MAP_REMOVE:
    case IR_MAP_HAS:
    case IR_MAP_LEN:
    case IR_MAP_SEED:
    case IR_MAP_HASH_KEY:
    case IR_MAP_BUCKET_INDEX:
    case IR_MAP_KEYS:
    case IR_MAP_VALUES:
    case IR_MAP_ENTRIES:
        carry_operand(l, &in->map_op.map);
        carry_operand(l, &in->map_op.key);
        carry_operand(l, &in->map_op.val);
        break;
    case IR_LIST_GET:
    case IR_STR_GET:
    case IR_LIST_PUSH:
    case IR_LIST_RESERVE:
    case IR_PTR_STORE:
    case IR_BINOP:
        carry_operand(l, &in->binop.lhs);
        carry_operand(l, &in->binop.rhs);
        break;
    case IR_LIST_SET:
        carry_operand(l, &in->list_set.list);
        carry_operand(l, &in->list_set.index);
        carry_operand(l, &in->list_set.val);
        break;
    case IR_CHECK:
        carry_operand(l, &in->check.operand);
        break;
    case IR_STORE_SLOT:
        carry_operand(l, &in->slot_op.val);
        break;
    case IR_TUPLE_GET:
    case IR_FIELD_GET:
        carry_operand(l, &in->field_get.base);
        break;
    case IR_FIELD_SET:
        carry_operand(l, &in->field_set.val);
        break;
    case IR_LIST_NEW:
        carry_args(l, in->list_new.arg_start, in->list_new.arg_count);
        break;
    case IR_TUPLE_INIT:
    case IR_STRUCT_INIT:
        carry_args(l, in->struct_init.arg_start, in->struct_init.arg_count);
        break;
    case IR_CALL:
        carry_operand(l, &in->call.env);
        carry_args(l, in->call.arg_start, in->call.arg_count);
        break;
    case IR_CLOSURE_NEW:
        carry_args(l, in->closure_new.arg_start, in->closure_new.arg_count);
        break;
    case IR_SPAWN:
        carry_args(l, in->spawn.arg_start, in->spawn.arg_count);
        break;
    case IR_CALL_INDIRECT:
        carry_operand(l, &in->call_indirect.callee);
        carry_args(l, in->call_indirect.arg_start, in->call_indirect.arg_count);
        break;
    case IR_STR_BUILD:
        for (uint32_t i = 0; i < in->str_build.part_count; i++) {
            ir_str_part_t *part = &l->fn->str_parts.items[in->str_build.part_start + i];
            if (part->is_hole) {
                carry_operand(l, &part->val);
            }
        }
        break;
    case IR_STR_SLICE:
        carry_operand(l, &in->str_slice.str);
        carry_operand(l, &in->str_slice.start);
        carry_operand(l, &in->str_slice.end);
        break;
    case IR_STR_CASE:
    case IR_STR_REPEAT:
    case IR_STR_JOIN:
        carry_operand(l, &in->str_alloc.a);
        carry_operand(l, &in->str_alloc.b);
        break;
    }
}

ir_val_t lw_alloc_val(lower_t *l) {
    return l->fn->nvalues++;
}

/* Appends `in` to the current block (assigning `in.result` when value-yielding). */
ir_val_t lw_emit_inst(lower_t *l, ir_inst_t in, bool yields_value) {
    if (l->oom || l->error != nullptr || l->cur_bb >= l->blocks.len) {
        return IR_VAL_NONE;
    }
    carry_operands(l, &in);
    if (yields_value) {
        in.result = lw_alloc_val(l);
        val_def_t def = {.bb = l->cur_bb, .type = in.type};
        if (!array_push(l->arena, &l->defs, def)) {
            l->oom = true;
            return IR_VAL_NONE;
        }
    } else {
        in.result = IR_VAL_NONE;
    }
    in.node = l->node;
    if (!array_push(l->arena, &l->blocks.items[l->cur_bb].insts, in)) {
        l->oom = true;
        return IR_VAL_NONE;
    }
    return in.result;
}

void lw_emit_scope_enter(lower_t *l, uint32_t scope_id) {
    ir_inst_t in = {
        .op = IR_SCOPE_ENTER,
        .tok_op = TOK_EOF,
        .type = TYPE_UNIT,
        .aux_type = TYPE_NONE,
        .scope_id = scope_id,
    };
    (void)lw_emit_inst(l, in, false);
}

void lw_emit_scope_exit(lower_t *l, uint32_t scope_id) {
    ir_inst_t in = {
        .op = IR_SCOPE_EXIT,
        .tok_op = TOK_EOF,
        .type = TYPE_UNIT,
        .aux_type = TYPE_NONE,
        .scope_id = scope_id,
    };
    (void)lw_emit_inst(l, in, false);
}

/* Emits scope exits from `from_depth` down to `to_depth` without mutating `l->scope_stack`. */
void lw_emit_unwind_scope_range(lower_t *l, uint32_t from_depth, uint32_t to_depth) {
    if (from_depth > l->scope_stack.len) {
        from_depth = (uint32_t)l->scope_stack.len;
    }
    for (uint32_t i = from_depth; i > to_depth; i--) {
        lw_emit_scope_exit(l, l->scope_stack.items[i - 1]);
    }
}

/* Emits scope exits down to `target_depth` without mutating `l->scope_stack`. */
void lw_emit_unwind_scopes(lower_t *l, uint32_t target_depth) {
    lw_emit_unwind_scope_range(l, (uint32_t)l->scope_stack.len, target_depth);
}

void lw_set_term(lower_t *l, ir_term_t term) {
    if (l->oom || l->error != nullptr || l->cur_bb >= l->blocks.len) {
        return;
    }
    blk_build_t *bb = &l->blocks.items[l->cur_bb];
    if (bb->has_term) {
        return;
    }
    carry_operand(l, &term.cond);
    carry_operand(l, &term.ret_val);
    bb->term = term;
    bb->has_term = true;
}

void lw_emit_br(lower_t *l, ir_block_id_t target) {
    lw_set_term(l, (ir_term_t){.kind = IR_TERM_BR, .cond = IR_VAL_NONE, .ret_val = IR_VAL_NONE,
                            .target = target});
}

void lw_emit_cond_br(lower_t *l, ir_val_t cond, ir_block_id_t then_bb, ir_block_id_t else_bb) {
    lw_set_term(l, (ir_term_t){.kind = IR_TERM_COND_BR, .cond = cond, .ret_val = IR_VAL_NONE,
                            .target = then_bb, .else_bb = else_bb});
}

void lw_emit_ret(lower_t *l, ir_val_t val) {
    lw_set_term(l, (ir_term_t){.kind = IR_TERM_RET, .cond = IR_VAL_NONE, .ret_val = val});
}

void lw_emit_unreachable(lower_t *l) {
    lw_set_term(l, (ir_term_t){.kind = IR_TERM_UNREACHABLE, .cond = IR_VAL_NONE,
                            .ret_val = IR_VAL_NONE});
}

/* Allocates a hidden temporary frame slot (used for short-circuit `&&` / `||`). */
ir_slot_id_t lw_alloc_temp_slot(lower_t *l, type_id_t ty) {
    uint32_t cur_scope = l->scope_stack.len > 0
                             ? l->scope_stack.items[l->scope_stack.len - 1]
                             : UINT32_MAX;
    ir_slot_id_t id = (ir_slot_id_t)l->fn->slots.len;
    ir_slot_t slot = {
        .type = ty,
        .scope_id = cur_scope,
        .kind = BIND_TILDE,
        .is_receiver = false,
        .alloc_kind = IR_ALLOC_NONE,
        .alloc_scope = UINT32_MAX,
    };
    if (!array_push(l->arena, &l->fn->slots, slot)) {
        l->oom = true;
        return 0;
    }
    return id;
}

ir_val_t lw_emit_load_slot(lower_t *l, ir_slot_id_t slot, type_id_t ty) {
    ir_inst_t in = {
        .op = IR_LOAD_SLOT,
        .tok_op = TOK_EOF,
        .type = ty,
        .aux_type = TYPE_NONE,
        .slot_op = {.slot = slot, .val = IR_VAL_NONE},
    };
    return lw_emit_inst(l, in, true);
}

void lw_emit_store_slot(lower_t *l, ir_slot_id_t slot, ir_val_t val) {
    ir_inst_t in = {
        .op = IR_STORE_SLOT,
        .tok_op = TOK_EOF,
        .type = TYPE_UNIT,
        .aux_type = TYPE_NONE,
        .slot_op = {.slot = slot, .val = val},
    };
    (void)lw_emit_inst(l, in, false);
}

ir_val_t lw_emit_const_bool(lower_t *l, bool b) {
    ir_inst_t in = {
        .op = IR_CONST_BOOL,
        .tok_op = TOK_EOF,
        .type = TYPE_BOOL,
        .aux_type = TYPE_NONE,
        .bval = b,
    };
    return lw_emit_inst(l, in, true);
}

ir_val_t lw_emit_const_fn(lower_t *l, type_id_t fn_ty, instance_id_t target) {
    ir_inst_t in = {
        .op = IR_CONST_FN,
        .tok_op = TOK_EOF,
        .type = fn_ty,
        .aux_type = TYPE_NONE,
        .fn_ref = {.target = target},
    };
    return lw_emit_inst(l, in, true);
}

ir_val_t lw_emit_binop(lower_t *l, token_kind_t op, type_id_t op_ty, type_id_t res_ty,
                           ir_val_t lhs, ir_val_t rhs) {
    ir_inst_t in = {
        .op = IR_BINOP,
        .tok_op = op,
        .type = res_ty,
        .aux_type = op_ty,
        .binop = {.lhs = lhs, .rhs = rhs},
    };
    return lw_emit_inst(l, in, true);
}

ir_val_t lw_emit_unop(lower_t *l, token_kind_t op, type_id_t ty, ir_val_t operand) {
    ir_inst_t in = {
        .op = IR_UNOP,
        .tok_op = op,
        .type = ty,
        .aux_type = TYPE_NONE,
        .unop = {.operand = operand},
    };
    return lw_emit_inst(l, in, true);
}

ir_val_t lw_emit_field_get(lower_t *l, ir_val_t base, shape_id_t sid, uint32_t field_index,
                               type_id_t field_ty) {
    ir_inst_t in = {
        .op = IR_FIELD_GET,
        .tok_op = TOK_EOF,
        .type = field_ty,
        .aux_type = TYPE_NONE,
        .field_get = {.base = base, .shape = sid, .field_index = field_index},
    };
    return lw_emit_inst(l, in, true);
}

ir_val_t lw_emit_union_wrap(lower_t *l, ir_val_t val, type_id_t src_ty, type_id_t sum_ty,
                            uint32_t variant_idx) {
    ir_inst_t in = {
        .op = IR_UNION_WRAP,
        .tok_op = TOK_EOF,
        .type = sum_ty,
        .aux_type = src_ty,
        .union_op = {.operand = val, .variant_idx = variant_idx},
    };
    return lw_emit_inst(l, in, true);
}

/*
 * Widens `val` (of type `src_ty`) into `target_ty` when `target_ty` is a
 * `TYPE_KIND_UNION` containing `src_ty` (or all variants of `src_ty` if
 * `src_ty` is a narrower union). Returns `val` unchanged otherwise.
 */
ir_val_t lw_maybe_wrap_sum(lower_t *l, ir_val_t val, type_id_t src_ty, type_id_t target_ty) {
    if (src_ty == target_ty || !type_is_union(&l->check->types, target_ty)) {
        return val;
    }
    if (!type_is_union(&l->check->types, src_ty)) {
        uint32_t vidx = type_union_variant_index(&l->check->types, target_ty, src_ty);
        if (vidx == UINT32_MAX) {
            lw_fail(l, "type %" PRIu32 " is not a variant of target union %" PRIu32,
                    src_ty, target_ty);
            return IR_VAL_NONE;
        }
        if (src_ty == TYPE_UNIT && val == IR_VAL_NONE) {
            ir_inst_t u = {.op = IR_CONST_UNIT, .tok_op = TOK_EOF, .type = TYPE_UNIT,
                           .aux_type = TYPE_NONE};
            val = lw_emit_inst(l, u, true);
        }
        return lw_emit_union_wrap(l, val, src_ty, target_ty, vidx);
    }
    if (type_is_union(&l->check->types, src_ty)) {
        const union_sig_t *us = type_union_sig(&l->check->types, src_ty);
        if (us == nullptr || us->nvariants == 0) {
            return val;
        }
        for (uint32_t v = 0; v < us->nvariants; v++) {
            type_id_t vty = us->variants[v];
            if (type_union_variant_index(&l->check->types, target_ty, vty) == UINT32_MAX) {
                lw_fail(l, "variant %" PRIu32 " not in target union %" PRIu32, vty, target_ty);
                return IR_VAL_NONE;
            }
        }
        return lw_emit_union_wrap(l, val, src_ty, target_ty, UINT32_MAX);
    }
    return val;
}

/* True when `node` is an untagged integer literal, optionally wrapped in `(...)` or `-`. */
bool lw_is_int_literal_expr(const ast_t *ast, node_id_t id) {
    for (const ast_node_t *node = ast_get(ast, id); node != nullptr;
         node = ast_get(ast, id)) {
        if (node->kind == AST_GROUP || (node->kind == AST_UNARY && node->op == TOK_MINUS)) {
            id = node->a;
            continue;
        }
        return type_is_int_literal(ast, id);
    }
    return false;
}

/* True when `id` is a direct unary `-` applied to an AST_NUMBER literal. */
bool lw_is_negated_number(const ast_t *ast, node_id_t id, node_id_t *lit_out) {
    const ast_node_t *node = ast_get(ast, id);
    if (node == nullptr || node->kind != AST_UNARY || node->op != TOK_MINUS) {
        return false;
    }
    const ast_node_t *child = ast_get(ast, node->a);
    if (child == nullptr || child->kind != AST_NUMBER) {
        return false;
    }
    if (lit_out != nullptr) {
        *lit_out = node->a;
    }
    return true;
}

/* Evaluates a numeric literal node (with optional unary `-` folding) into IR. */
ir_val_t lw_lower_literal(lower_t *l, node_id_t lit_id, bool negated, type_id_t ty) {
    literal_val_t val = {0};
    literal_status_t st = type_eval_literal(l->check->ast, lit_id, negated,
                                            type_is_int(ty) ? ty : TYPE_NONE, &val);
    if (st != LITERAL_OK) {
        lw_fail(l, "failed to evaluate literal at node #%" PRIu32 " (status %d)", lit_id, (int)st);
        return IR_VAL_NONE;
    }
    if (type_is_float(ty)) {
        ir_inst_t in = {
            .op = IR_CONST_FLOAT,
            .tok_op = TOK_EOF,
            .type = ty,
            .aux_type = TYPE_NONE,
            .fval = val.f,
        };
        return lw_emit_inst(l, in, true);
    }
    ir_inst_t in = {
        .op = IR_CONST_INT,
        .tok_op = TOK_EOF,
        .type = ty,
        .aux_type = TYPE_NONE,
        .ival = val.u,
    };
    return lw_emit_inst(l, in, true);
}

/* Accessors that transparently read either the main AST or an active hole AST. */
const ast_t *lw_cur_ast(const lower_t *l) {
    return l->hole_ast != nullptr ? l->hole_ast : l->check->ast;
}

type_id_t lw_cur_type_of(const lower_t *l, node_id_t id) {
    if (l->hole_ast != nullptr) {
        return id < l->hole_count ? l->hole_types[id] : TYPE_NONE;
    }
    return check_type_of(l->check, l->inst->id, id);
}

symbol_id_t lw_cur_symbol_of(const lower_t *l, node_id_t id) {
    if (l->hole_ast != nullptr) {
        return id < l->hole_count ? l->hole_symbols[id] : SYMBOL_NONE;
    }
    return check_symbol_of(l->check, l->inst->id, id);
}

shape_id_t lw_cur_shape_of(const lower_t *l, node_id_t id) {
    if (l->hole_ast != nullptr) {
        return id < l->hole_count ? l->hole_shapes[id] : SHAPE_NONE;
    }
    return l->check->names.shape_of[id];
}

uint16_t lw_cur_flags_of(const lower_t *l, node_id_t id) {
    if (l->hole_ast != nullptr) {
        return id < l->hole_count ? l->hole_flags[id] : 0;
    }
    return l->check->names.flags[id];
}

instance_id_t lw_cur_call_target(const lower_t *l, node_id_t id) {
    if (l->hole_ast != nullptr) {
        return id < l->hole_count ? l->hole_targets[id] : INSTANCE_NONE;
    }
    return check_call_target(l->check, l->inst->id, id);
}

/* Decodes an AST_STRING literal, interns it in the module pool, and emits IR_CONST_STR. */
ir_val_t lw_lower_str_literal(lower_t *l, node_id_t id) {
    str_t decoded = {0};
    string_status_t st = type_decode_string(l->arena, lw_cur_ast(l), id, &decoded);
    if (st == STRING_OOM) {
        l->oom = true;
        return IR_VAL_NONE;
    }
    if (st != STRING_OK) {
        lw_fail(l, "failed to decode string literal at node #%" PRIu32 " (status %d)", id, (int)st);
        return IR_VAL_NONE;
    }
    uint32_t str_id = lw_intern_string(l, decoded);
    if (l->oom) {
        return IR_VAL_NONE;
    }
    const ast_node_t *snode = ast_get(lw_cur_ast(l), id);
    type_id_t sty = (snode != nullptr && snode->kind == AST_BYTES)
                        ? TYPE_BYTES
                        : ((snode != nullptr && snode->kind == AST_LOCATOR) ? TYPE_LOCATOR
                                                                            : TYPE_STR);
    ir_inst_t in = {
        .op = IR_CONST_STR,
        .tok_op = TOK_EOF,
        .type = sty,
        .aux_type = TYPE_NONE,
        .str_id = str_id,
    };
    return lw_emit_inst(l, in, true);
}

