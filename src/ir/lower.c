/*
 * ir/lower.c - Lowering checked xo AST (`check_t`) into typed xo IR.
 *
 * Structure
 * ---------
 * 1. String pool interning (deduplicated byte slices, first-appearance order).
 * 2. Per-function block/instruction builders (instructions accumulate per block
 *    during lowering so switching between CFG targets never interleaves ranges,
 *    then reachable blocks are compacted and flattened into `ir_fn_t.insts`).
 * 3. Compile-time constant expression lowering (for `#` constants and shape
 *    field defaults, mirroring types/check.c).
 * 4. Expression lowering (literals, unary `-` folding, binary ops, short-
 *    circuit `&&`/`||` via temporary bool slots, casts, shapes, fields,
 *    receivers, calls, builtin `print`).
 * 5. Statement and control-flow lowering (bindings, assignments, `?`/`:` chains,
 *    `*` loops with `<`/`>`, `|` matches, `^` returns, lexical scope markers).
 */

#include "ir/lower.h"

#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "ir/lower_internal.h"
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

ir_val_t lw_alloc_val(lower_t *l) {
    return l->fn->nvalues++;
}

/* Appends `in` to the current block (assigning `in.result` when value-yielding). */
ir_val_t lw_emit_inst(lower_t *l, ir_inst_t in, bool yields_value) {
    if (l->oom || l->error != nullptr || l->cur_bb >= l->blocks.len) {
        return IR_VAL_NONE;
    }
    if (yields_value) {
        in.result = lw_alloc_val(l);
    } else {
        in.result = IR_VAL_NONE;
    }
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

/* Emits scope exits down to `target_depth` without mutating `l->scope_stack`. */
void lw_emit_unwind_scopes(lower_t *l, uint32_t target_depth) {
    for (size_t i = l->scope_stack.len; i > target_depth; i--) {
        lw_emit_scope_exit(l, l->scope_stack.items[i - 1]);
    }
}

void lw_set_term(lower_t *l, ir_term_t term) {
    if (l->oom || l->error != nullptr || l->cur_bb >= l->blocks.len) {
        return;
    }
    blk_build_t *bb = &l->blocks.items[l->cur_bb];
    if (bb->has_term) {
        return;
    }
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

ir_val_t lw_emit_const_fn(lower_t *l, type_id_t fn_ty) {
    ir_inst_t in = {
        .op = IR_CONST_FN,
        .tok_op = TOK_EOF,
        .type = fn_ty,
        .aux_type = TYPE_NONE,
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
    ir_inst_t in = {
        .op = IR_CONST_STR,
        .tok_op = TOK_EOF,
        .type = TYPE_STR,
        .aux_type = TYPE_NONE,
        .str_id = str_id,
    };
    return lw_emit_inst(l, in, true);
}

ir_val_t lw_lower_expr(lower_t *l, node_id_t id);

static ir_val_t lower_logical_binary(lower_t *l, node_id_t left_id, node_id_t right_id,
                                     bool is_and) {
    ir_val_t lhs = lw_lower_expr(l, left_id);
    if (l->oom || l->error != nullptr) {
        return IR_VAL_NONE;
    }
    ir_slot_id_t tmp = lw_alloc_temp_slot(l, TYPE_BOOL);
    ir_block_id_t short_bb = lw_new_block(l, is_and ? "and.short" : "or.short");
    ir_block_id_t rhs_bb = lw_new_block(l, is_and ? "and.rhs" : "or.rhs");
    ir_block_id_t end_bb = lw_new_block(l, is_and ? "and.end" : "or.end");
    if (is_and) {
        lw_emit_cond_br(l, lhs, rhs_bb, short_bb);
    } else {
        lw_emit_cond_br(l, lhs, short_bb, rhs_bb);
    }

    l->cur_bb = short_bb;
    ir_val_t sv = lw_emit_const_bool(l, !is_and);
    lw_emit_store_slot(l, tmp, sv);
    lw_emit_br(l, end_bb);

    l->cur_bb = rhs_bb;
    ir_val_t rhs = lw_lower_expr(l, right_id);
    lw_emit_store_slot(l, tmp, rhs);
    lw_emit_br(l, end_bb);

    l->cur_bb = end_bb;
    return lw_emit_load_slot(l, tmp, TYPE_BOOL);
}

/* Lowers a named shape literal `name{ f: v, ... }`, filling defaults for omitted fields. */

static bool is_fn_type(const lower_t *l, type_id_t id) {
    const type_t *t = type_get(&l->check->types, id);
    return t != nullptr && t->kind == TYPE_KIND_FN;
}


static ir_val_t lower_symbol_ref(lower_t *l, node_id_t id, symbol_id_t sym_id, type_id_t ty) {
    if (sym_id == SYMBOL_NONE) {
        lw_fail(l, "missing symbol for ident #%" PRIu32, id);
        return IR_VAL_NONE;
    }
    const symbol_t *sym = &l->check->names.symbols.items[sym_id];
    if (sym->fn_value != NODE_NONE || is_fn_type(l, ty)) {
        return lw_emit_const_fn(l, ty);
    }
    if (sym->kind == BIND_HASH &&
        (l->check->names.flags[sym->decl] & RESOLVE_F_CONSTANT) != 0) {
        const ast_node_t *decl = ast_get(l->check->ast, sym->decl);
        if (decl == nullptr || decl->kind != AST_BIND_ITEM) {
            lw_fail(l, "invalid '#' constant declaration #%" PRIu32, sym->decl);
            return IR_VAL_NONE;
        }
        type_id_t dummy = TYPE_NONE;
        const ast_t *saved_hole = l->hole_ast;
        l->hole_ast = nullptr;
        ir_val_t cv = lw_lower_const_expr(l, decl->b, TYPE_NONE, &dummy);
        l->hole_ast = saved_hole;
        return cv;
    }
    if (sym->fn != l->inst->key.fn.node || sym->slot.index >= l->inst->nslots) {
        lw_fail(l, "missing slot %" PRIu32 " for symbol %" PRIu32 " in instance %" PRIu32,
             sym->slot.index, sym_id, l->inst->id);
        return IR_VAL_NONE;
    }
    return lw_emit_load_slot(l, sym->slot.index, ty);
}

ir_val_t lw_lower_expr(lower_t *l, node_id_t id) {
    const ast_t *ast = lw_cur_ast(l);
    const ast_node_t *node = ast_get(ast, id);
    if (node == nullptr) {
        lw_fail(l, "missing AST node #%" PRIu32, id);
        return IR_VAL_NONE;
    }
    type_id_t ty = lw_cur_type_of(l, id);
    if (ty == TYPE_NONE || type_is_sentinel(ty)) {
        lw_fail(l, "missing checked type for %s (#%" PRIu32 ") in instance %" PRIu32,
             ast_kind_name(node->kind), id, l->inst->id);
        return IR_VAL_NONE;
    }

    switch (node->kind) {
    case AST_NUMBER:
    case AST_TAGGED: {
        literal_val_t val = {0};
        literal_status_t st = type_eval_literal(ast, id, false,
                                                type_is_int(ty) ? ty : TYPE_NONE, &val);
        if (st != LITERAL_OK) {
            lw_fail(l, "failed to evaluate literal at node #%" PRIu32 " (status %d)", id, (int)st);
            return IR_VAL_NONE;
        }
        if (type_is_float(ty)) {
            ir_inst_t in = {.op = IR_CONST_FLOAT, .tok_op = TOK_EOF, .type = ty,
                            .aux_type = TYPE_NONE, .fval = val.f};
            return lw_emit_inst(l, in, true);
        }
        ir_inst_t in = {.op = IR_CONST_INT, .tok_op = TOK_EOF, .type = ty,
                        .aux_type = TYPE_NONE, .ival = val.u};
        return lw_emit_inst(l, in, true);
    }
    case AST_TRUE:
        return lw_emit_const_bool(l, true);
    case AST_FALSE:
        return lw_emit_const_bool(l, false);
    case AST_STRING:
        if (l->hole_ast == nullptr && check_interp_of(l->check, id) != nullptr) {
            return lw_lower_interp_string(l, id);
        }
        return lw_lower_str_literal(l, id);
    case AST_LIST: {
        node_list_t elems = ast_kids(ast, id);
        ir_val_t *vals = elems.len > 0 ? arena_alloc(l->arena, elems.len * sizeof *vals) : nullptr;
        if (elems.len > 0 && vals == nullptr) {
            l->oom = true;
            return IR_VAL_NONE;
        }
        for (uint32_t i = 0; i < elems.len; i++) {
            vals[i] = lw_lower_expr(l, elems.items[i]);
            if (l->oom || l->error != nullptr) {
                return IR_VAL_NONE;
            }
        }
        uint32_t start = (uint32_t)l->fn->args.len;
        for (uint32_t i = 0; i < elems.len; i++) {
            if (!array_push(l->arena, &l->fn->args, vals[i])) {
                l->oom = true;
                return IR_VAL_NONE;
            }
        }
        ir_inst_t in = {
            .op = IR_LIST_NEW,
            .tok_op = TOK_EOF,
            .type = ty,
            .aux_type = TYPE_NONE,
            .list_new = {
                .arg_start = start,
                .arg_count = elems.len,
                .kind = IR_ALLOC_NONE,
                .scope_id = UINT32_MAX,
            },
        };
        return lw_emit_inst(l, in, true);
    }
    case AST_INDEX: {
        ir_val_t list = lw_lower_expr(l, node->a);
        ir_val_t idx = lw_lower_expr(l, node->b);
        if (l->oom || l->error != nullptr) {
            return IR_VAL_NONE;
        }
        type_id_t idx_ty = lw_cur_type_of(l, node->b);
        ir_inst_t in = {
            .op = IR_LIST_GET,
            .tok_op = TOK_EOF,
            .type = ty,
            .aux_type = idx_ty,
            .binop = {.lhs = list, .rhs = idx},
        };
        return lw_emit_inst(l, in, true);
    }
    case AST_GROUP:
        return lw_lower_expr(l, node->a);
    case AST_FUNCTION:
        return lw_emit_const_fn(l, ty);
    case AST_IDENT:
        return lower_symbol_ref(l, id, lw_cur_symbol_of(l, id), ty);
    case AST_UNARY: {
        node_id_t lit = NODE_NONE;
        if (lw_is_negated_number(ast, id, &lit)) {
            literal_val_t val = {0};
            literal_status_t st = type_eval_literal(ast, lit, true,
                                                    type_is_int(ty) ? ty : TYPE_NONE, &val);
            if (st != LITERAL_OK) {
                lw_fail(l, "failed to evaluate negated literal at node #%" PRIu32, lit);
                return IR_VAL_NONE;
            }
            if (type_is_float(ty)) {
                ir_inst_t in = {.op = IR_CONST_FLOAT, .tok_op = TOK_EOF, .type = ty,
                                .aux_type = TYPE_NONE, .fval = val.f};
                return lw_emit_inst(l, in, true);
            }
            ir_inst_t in = {.op = IR_CONST_INT, .tok_op = TOK_EOF, .type = ty,
                            .aux_type = TYPE_NONE, .ival = val.u};
            return lw_emit_inst(l, in, true);
        }
        ir_val_t operand = lw_lower_expr(l, node->a);
        if (l->oom || l->error != nullptr) {
            return IR_VAL_NONE;
        }
        return lw_emit_unop(l, (token_kind_t)node->op, ty, operand);
    }
    case AST_BINARY: {
        token_kind_t op = (token_kind_t)node->op;
        if (op == TOK_AMP_AMP || op == TOK_PIPE_PIPE) {
            return lower_logical_binary(l, node->a, node->b, op == TOK_AMP_AMP);
        }
        ir_val_t lhs = lw_lower_expr(l, node->a);
        ir_val_t rhs = lw_lower_expr(l, node->b);
        if (l->oom || l->error != nullptr) {
            return IR_VAL_NONE;
        }
        type_id_t op_ty = lw_cur_type_of(l, node->a);
        return lw_emit_binop(l, op, op_ty, ty, lhs, rhs);
    }
    case AST_CAST: {
        ir_val_t operand = lw_lower_expr(l, node->b);
        if (l->oom || l->error != nullptr) {
            return IR_VAL_NONE;
        }
        type_id_t src = lw_cur_type_of(l, node->b);
        ir_inst_t in = {
            .op = IR_CAST,
            .tok_op = TOK_EOF,
            .type = ty,
            .aux_type = src,
            .unop = {.operand = operand},
        };
        return lw_emit_inst(l, in, true);
    }
    case AST_NAMED_STRUCT:
        return lw_lower_named_struct(l, id, node, ty);
    case AST_FIELD: {
        if ((lw_cur_flags_of(l, id) & RESOLVE_F_MOD_REF) != 0) {
            return lower_symbol_ref(l, id, lw_cur_symbol_of(l, id), ty);
        }
        ir_val_t base = lw_lower_expr(l, node->a);
        if (l->oom || l->error != nullptr) {
            return IR_VAL_NONE;
        }
        type_id_t base_ty = lw_cur_type_of(l, node->a);
        str_t fname = ast_node_text(ast, node->b);
        if (type_is_list(&l->check->types, base_ty) && str_eq_cstr(fname, "len")) {
            ir_inst_t in = {
                .op = IR_LIST_LEN,
                .tok_op = TOK_EOF,
                .type = TYPE_I64,
                .aux_type = base_ty,
                .unop = {.operand = base},
            };
            return lw_emit_inst(l, in, true);
        }
        shape_id_t sid = type_shape_id(&l->check->types, base_ty);
        const shape_member_t *mem = resolve_find_member(&l->check->names, sid, fname);
        if (mem == nullptr || mem->kind != MEMBER_FIELD) {
            lw_fail(l, "missing field '%.*s' at node #%" PRIu32, STR_ARG(fname), id);
            return IR_VAL_NONE;
        }
        return lw_emit_field_get(l, base, sid, mem->field_index, ty);
    }
    case AST_RECEIVER: {
        shape_id_t sid = lw_cur_shape_of(l, id);
        ir_val_t self = lw_load_receiver(l, sid);
        if (l->oom || l->error != nullptr || node->a == NODE_NONE) {
            return self;
        }
        str_t fname = ast_node_text(ast, node->a);
        const shape_member_t *mem = resolve_find_member(&l->check->names, sid, fname);
        if (mem == nullptr || mem->kind != MEMBER_FIELD) {
            lw_fail(l, "missing receiver field '%.*s' at node #%" PRIu32, STR_ARG(fname), id);
            return IR_VAL_NONE;
        }
        return lw_emit_field_get(l, self, sid, mem->field_index, ty);
    }
    case AST_CALL: {
        if ((lw_cur_flags_of(l, id) & RESOLVE_F_BUILTIN_PRINT) != 0) {
            node_list_t arg_nodes = ast_kids(ast, id);
            if (arg_nodes.len != 1) {
                lw_fail(l, "invalid arity for builtin print");
                return IR_VAL_NONE;
            }
            ir_val_t arg = lw_lower_expr(l, arg_nodes.items[0]);
            if (l->oom || l->error != nullptr) {
                return IR_VAL_NONE;
            }
            type_id_t aty = lw_cur_type_of(l, arg_nodes.items[0]);
            ir_inst_t in = {
                .op = IR_PRINT,
                .tok_op = TOK_EOF,
                .type = TYPE_UNIT,
                .aux_type = aty,
                .unop = {.operand = arg},
            };
            (void)lw_emit_inst(l, in, false);
            return IR_VAL_NONE;
        }
        if ((lw_cur_flags_of(l, id) & RESOLVE_F_SLEEP_MS) != 0) {
            node_list_t arg_nodes = ast_kids(ast, id);
            if (arg_nodes.len != 1) {
                lw_fail(l, "invalid arity for runtime.sleep_ms");
                return IR_VAL_NONE;
            }
            ir_val_t arg = lw_lower_expr(l, arg_nodes.items[0]);
            if (l->oom || l->error != nullptr) {
                return IR_VAL_NONE;
            }
            ir_inst_t in = {
                .op = IR_SLEEP_MS,
                .tok_op = TOK_EOF,
                .type = TYPE_UNIT,
                .aux_type = TYPE_I64,
                .unop = {.operand = arg},
            };
            (void)lw_emit_inst(l, in, false);
            return IR_VAL_NONE;
        }
        if ((lw_cur_flags_of(l, id) & RESOLVE_F_NOW_MS) != 0) {
            ir_inst_t in = {
                .op = IR_NOW_MS,
                .tok_op = TOK_EOF,
                .type = TYPE_I64,
                .aux_type = TYPE_NONE,
            };
            return lw_emit_inst(l, in, true);
        }
        instance_id_t target = lw_cur_call_target(l, id);
        if (target == INSTANCE_NONE || target >= l->check->instances.len) {
            lw_fail(l, "missing call target for call #%" PRIu32 " in instance %" PRIu32,
                 id, l->inst->id);
            return IR_VAL_NONE;
        }
        const ast_node_t *callee = ast_get(ast, node->a);
        bool is_method = callee != nullptr &&
                         ((callee->kind == AST_FIELD &&
                           (lw_cur_flags_of(l, node->a) & RESOLVE_F_MOD_REF) == 0) ||
                          (callee->kind == AST_RECEIVER && callee->a != NODE_NONE));
        node_list_t arg_nodes = ast_kids(ast, id);
        uint32_t total = arg_nodes.len + (is_method ? 1u : 0u);
        ir_val_t *vals = total > 0 ? arena_alloc(l->arena, total * sizeof *vals) : nullptr;
        if (total > 0 && vals == nullptr) {
            l->oom = true;
            return IR_VAL_NONE;
        }
        uint32_t base = 0;
        if (is_method) {
            if (callee->kind == AST_RECEIVER) {
                vals[0] = lw_load_receiver(l, lw_cur_shape_of(l, node->a));
            } else {
                vals[0] = lw_lower_expr(l, callee->a);
            }
            base = 1;
        }
        for (uint32_t i = 0; i < arg_nodes.len; i++) {
            vals[base + i] = lw_lower_expr(l, arg_nodes.items[i]);
        }
        if (l->oom || l->error != nullptr) {
            return IR_VAL_NONE;
        }
        uint32_t arg_start = (uint32_t)l->fn->args.len;
        for (uint32_t i = 0; i < total; i++) {
            if (!array_push(l->arena, &l->fn->args, vals[i])) {
                l->oom = true;
                return IR_VAL_NONE;
            }
        }
        ir_inst_t in = {
            .op = IR_CALL,
            .tok_op = TOK_EOF,
            .type = ty,
            .aux_type = TYPE_NONE,
            .call = {.target = target, .arg_start = arg_start, .arg_count = total},
        };
        return lw_emit_inst(l, in, true);
    }
    default:
        lw_fail(l, "unsupported expression %s (#%" PRIu32 ")", ast_kind_name(node->kind), id);
        return IR_VAL_NONE;
    }
}

void lw_store_symbol(lower_t *l, symbol_id_t sym_id, ir_val_t val) {
    if (sym_id == SYMBOL_NONE || sym_id >= l->check->names.symbols.len) {
        lw_fail(l, "invalid symbol %" PRIu32 " for store", sym_id);
        return;
    }
    const symbol_t *sym = &l->check->names.symbols.items[sym_id];
    if (sym->fn != l->inst->key.fn.node || sym->slot.index >= l->inst->nslots) {
        lw_fail(l, "slot out of range for symbol %" PRIu32, sym_id);
        return;
    }
    type_id_t st = l->inst->slot_types[sym->slot.index];
    if (st == TYPE_NONE || st == TYPE_UNIT || type_is_sentinel(st)) {
        return;
    }
    lw_emit_store_slot(l, sym->slot.index, val);
}

void lw_lower_block(lower_t *l, node_id_t block_id);

/* Lowers a contiguous `?` / `: cond` / `:` chain starting at `stmts[start]`. */

static void lower_bind_item(lower_t *l, node_id_t item_id) {
    const ast_node_t *item = ast_get(l->check->ast, item_id);
    if (item == nullptr || item->kind != AST_BIND_ITEM) {
        return;
    }
    const ast_node_t *init = ast_get(l->check->ast, item->b);
    if (init == nullptr) {
        lw_fail(l, "bind item #%" PRIu32 " has no initializer", item_id);
        return;
    }
    /* A function literal binds no runtime value. */
    if (init->kind == AST_FUNCTION) {
        return;
    }
    ir_val_t val = lw_lower_expr(l, item->b);
    if (l->oom || l->error != nullptr) {
        return;
    }
    symbol_id_t sym_id = check_symbol_of(l->check, l->inst->id, item_id);
    lw_store_symbol(l, sym_id, val);
}

/* Lowers an index or append assignment (`~ xs[i] = v`, `~ xs[] = v`, `~ obj.f[] = v`, `~ .f[i] = v`). */
void lw_lower_index_assign(lower_t *l, const ast_node_t *node) {
    const ast_t *ast = l->check->ast;
    const ast_node_t *leaf = ast_get(ast, node->a);
    bool is_append = (leaf->flags & AST_F_APPEND) != 0;
    ir_val_t list_val = lw_lower_expr(l, leaf->a);
    ir_val_t idx_val = is_append ? IR_VAL_NONE : lw_lower_expr(l, leaf->b);
    ir_val_t rhs = lw_lower_expr(l, node->b);
    if (l->oom || l->error != nullptr) {
        return;
    }
    type_id_t list_ty = check_type_of(l->check, l->inst->id, leaf->a);
    type_id_t elem_ty = type_list_elem(&l->check->types, list_ty);
    if (is_append) {
        ir_inst_t in = {
            .op = IR_LIST_PUSH,
            .tok_op = TOK_EOF,
            .type = TYPE_UNIT,
            .aux_type = elem_ty,
            .binop = {.lhs = list_val, .rhs = rhs},
        };
        (void)lw_emit_inst(l, in, false);
    } else {
        type_id_t idx_ty = check_type_of(l->check, l->inst->id, leaf->b);
        ir_inst_t in = {
            .op = IR_LIST_SET,
            .tok_op = TOK_EOF,
            .type = TYPE_UNIT,
            .aux_type = elem_ty,
            .list_set = {
                .list = list_val,
                .index = idx_val,
                .val = rhs,
                .index_type = idx_ty,
            },
        };
        (void)lw_emit_inst(l, in, false);
    }
}

/* Lowers a field or nested-field assignment (`~ x.f = v`, `~ x.a.b = v`, `~ .f = v`). */

static void lower_return(lower_t *l, const ast_node_t *node) {
    if (node->a == NODE_NONE || l->inst->return_type == TYPE_UNIT) {
        if (node->a != NODE_NONE) {
            (void)lw_lower_expr(l, node->a);
        }
        lw_emit_unwind_scopes(l, 0);
        lw_emit_ret(l, IR_VAL_NONE);
        return;
    }
    ir_val_t val = lw_lower_expr(l, node->a);
    if (l->oom || l->error != nullptr) {
        return;
    }
    lw_emit_unwind_scopes(l, 0);
    lw_emit_ret(l, val);
}

void lw_lower_stmts(lower_t *l, node_id_t container_id) {
    const ast_t *ast = l->check->ast;
    node_list_t stmts = ast_kids(ast, container_id);
    uint32_t i = 0;
    while (i < stmts.len && !l->oom && l->error == nullptr) {
        node_id_t id = stmts.items[i];
        if ((l->check->names.flags[id] & RESOLVE_F_UNREACHABLE) != 0) {
            break;
        }
        if (lw_cur_terminated(l)) {
            break;
        }
        const ast_node_t *node = ast_get(ast, id);
        if (node == nullptr) {
            i++;
            continue;
        }
        switch (node->kind) {
        case AST_IMPORT:
        case AST_EXPORT:
        case AST_PERCENT_SHAPE:
        case AST_AT_SHAPE:
            i++;
            break;
        case AST_DOLLAR_BIND:
        case AST_TILDE_BIND:
        case AST_HASH_BIND: {
            node_list_t items = ast_kids(ast, id);
            for (uint32_t j = 0; j < items.len && !l->oom && l->error == nullptr; j++) {
                lower_bind_item(l, items.items[j]);
            }
            i++;
            break;
        }
        case AST_ASSIGN: {
            const ast_node_t *target = ast_get(ast, node->a);
            if (target != nullptr && target->kind == AST_INDEX) {
                lw_lower_index_assign(l, node);
                i++;
                break;
            }
            if (target != nullptr && (target->kind == AST_FIELD || target->kind == AST_RECEIVER)) {
                lw_lower_field_assign(l, node);
                i++;
                break;
            }
            ir_val_t val = lw_lower_expr(l, node->b);
            if (l->oom || l->error != nullptr) {
                return;
            }
            symbol_id_t sym_id = check_symbol_of(l->check, l->inst->id, node->a);
            lw_store_symbol(l, sym_id, val);
            i++;
            break;
        }
        case AST_IF:
            i = lw_lower_if_chain(l, stmts, i);
            break;
        case AST_LOOP:
            lw_lower_loop(l, node);
            i++;
            break;
        case AST_MATCH:
            lw_lower_match(l, id, node);
            i++;
            break;
        case AST_RETURN:
            lower_return(l, node);
            i++;
            break;
        case AST_BREAK: {
            if (l->loops.len == 0) {
                lw_fail(l, "break outside loop at node #%" PRIu32, id);
                return;
            }
            loop_ctx_t *loop = &l->loops.items[l->loops.len - 1];
            loop->has_break = true;
            lw_emit_unwind_scopes(l, loop->scope_depth);
            lw_emit_br(l, loop->break_bb);
            i++;
            break;
        }
        case AST_CONTINUE: {
            if (l->loops.len == 0) {
                lw_fail(l, "continue outside loop at node #%" PRIu32, id);
                return;
            }
            loop_ctx_t *loop = &l->loops.items[l->loops.len - 1];
            lw_emit_unwind_scopes(l, loop->scope_depth);
            lw_emit_br(l, loop->continue_bb);
            i++;
            break;
        }
        case AST_EXPR_STMT:
            (void)lw_lower_expr(l, node->a);
            i++;
            break;
        default:
            lw_fail(l, "unsupported statement %s (#%" PRIu32 ")", ast_kind_name(node->kind), id);
            return;
        }
    }
}

/* Enters `block_id`'s lexical scope (if recorded), lowers its statements, and exits it. */
void lw_lower_block(lower_t *l, node_id_t block_id) {
    const ast_node_t *block = ast_get(l->check->ast, block_id);
    if (block == nullptr || block->kind != AST_BLOCK) {
        return;
    }
    uint32_t scope_id = block_id < l->check->ast->nodes.len
                            ? l->check->names.scope_of[block_id]
                            : UINT32_MAX;
    bool pushed = false;
    if (scope_id != UINT32_MAX) {
        if (!array_push(l->arena, &l->scope_stack, scope_id)) {
            l->oom = true;
            return;
        }
        lw_emit_scope_enter(l, scope_id);
        pushed = true;
    }

    lw_lower_stmts(l, block_id);

    if (pushed) {
        if (!lw_cur_terminated(l)) {
            lw_emit_scope_exit(l, scope_id);
        }
        l->scope_stack.len--;
    }
}

/* Compacts reachable blocks into dense ids and flattens instructions into `fn->insts`. */
static void finalize_fn(lower_t *l) {
    uint32_t n = (uint32_t)l->blocks.len;
    if (n == 0) {
        return;
    }
    bool *reach = arena_alloc_zeroed(l->arena, n * sizeof *reach);
    ir_block_id_t *queue = arena_alloc(l->arena, n * sizeof *queue);
    ir_block_id_t *remap = arena_alloc(l->arena, n * sizeof *remap);
    if (reach == nullptr || queue == nullptr || remap == nullptr) {
        l->oom = true;
        return;
    }
    for (uint32_t i = 0; i < n; i++) {
        remap[i] = UINT32_MAX;
    }
    reach[0] = true;
    uint32_t head = 0;
    uint32_t tail = 0;
    queue[tail++] = 0;
    while (head < tail) {
        ir_block_id_t b = queue[head++];
        const blk_build_t *bb = &l->blocks.items[b];
        if (!bb->has_term) {
            continue;
        }
        if (bb->term.kind == IR_TERM_BR) {
            if (bb->term.target < n && !reach[bb->term.target]) {
                reach[bb->term.target] = true;
                queue[tail++] = bb->term.target;
            }
        } else if (bb->term.kind == IR_TERM_COND_BR) {
            if (bb->term.target < n && !reach[bb->term.target]) {
                reach[bb->term.target] = true;
                queue[tail++] = bb->term.target;
            }
            if (bb->term.else_bb < n && !reach[bb->term.else_bb]) {
                reach[bb->term.else_bb] = true;
                queue[tail++] = bb->term.else_bb;
            }
        }
    }

    uint32_t next_id = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (reach[i]) {
            remap[i] = next_id++;
        } else if (l->blocks.items[i].insts.len > 0) {
            /* Keep any block that unexpectedly defined values so nvalues stays consistent. */
            reach[i] = true;
            remap[i] = next_id++;
        }
    }

    for (uint32_t i = 0; i < n; i++) {
        if (!reach[i]) {
            continue;
        }
        blk_build_t *src = &l->blocks.items[i];
        uint32_t first_inst = (uint32_t)l->fn->insts.len;
        for (size_t k = 0; k < src->insts.len; k++) {
            if (!array_push(l->arena, &l->fn->insts, src->insts.items[k])) {
                l->oom = true;
                return;
            }
        }
        ir_term_t term = src->term;
        if (term.kind == IR_TERM_BR && term.target < n && remap[term.target] != UINT32_MAX) {
            term.target = remap[term.target];
        } else if (term.kind == IR_TERM_COND_BR) {
            if (term.target < n && remap[term.target] != UINT32_MAX) {
                term.target = remap[term.target];
            }
            if (term.else_bb < n && remap[term.else_bb] != UINT32_MAX) {
                term.else_bb = remap[term.else_bb];
            }
        }
        ir_block_t out = {
            .label = src->label,
            .first_inst = first_inst,
            .inst_count = (uint32_t)src->insts.len,
            .term = term,
            .has_term = src->has_term,
        };
        if (!array_push(l->arena, &l->fn->blocks, out)) {
            l->oom = true;
            return;
        }
    }
}

/* Builds display name for a function or method instance. */
static str_t make_fn_name(const fn_info_t *info, instance_id_t id) {
    if (id == 0) {
        return (str_t){.ptr = "<main>", .len = 6};
    }
    return info->name;
}

static void lower_fn(lower_t *l, const fn_instance_t *inst, ir_fn_t *fn) {
    const fn_info_t *info = &l->check->names.fns.items[inst->fn_info];
    l->inst = inst;
    l->info = info;
    l->fn = fn;
    l->is_main = inst->id == 0;
    l->blocks = (blk_build_array_t){0};
    l->scope_stack.len = 0;
    l->loops.len = 0;

    fn->id = inst->id;
    fn->name = make_fn_name(info, inst->id);
    fn->return_type = inst->return_type;
    fn->is_method = info->is_method;
    fn->shape = info->shape;
    fn->falls_off = info->falls_off;
    fn->recv_slot = UINT32_MAX;

    /* Populate declared frame slots. */
    if (inst->nslots > 0) {
        if (!array_reserve(l->arena, &fn->slots, inst->nslots)) {
            l->oom = true;
            return;
        }
        for (uint32_t s = 0; s < inst->nslots; s++) {
            ir_slot_t sl = {
                .type = inst->slot_types[s],
                .scope_id = UINT32_MAX,
                .kind = BIND_DOLLAR,
                .alloc_kind = IR_ALLOC_NONE,
                .alloc_scope = UINT32_MAX,
            };
            (void)array_push(l->arena, &fn->slots, sl);
        }
        for (size_t i = 0; i < l->check->names.symbols.len; i++) {
            const symbol_t *sym = &l->check->names.symbols.items[i];
            if (sym->fn != inst->key.fn.node || sym->slot.index >= inst->nslots) {
                continue;
            }
            ir_slot_t *sl = &fn->slots.items[sym->slot.index];
            sl->scope_id = sym->slot.scope;
            sl->name = sym->name;
            sl->kind = sym->kind;
            sl->is_receiver = info->is_method && (symbol_id_t)i == info->recv_sym;
            if (sl->is_receiver) {
                fn->recv_slot = sym->slot.index;
            }
        }
    }

    /* Record parameter slots in ABI order (receiver first for methods). */
    if (!l->is_main && inst->key.nargs > 0) {
        fn->params = arena_alloc(l->arena, inst->key.nargs * sizeof *fn->params);
        if (fn->params == nullptr) {
            l->oom = true;
            return;
        }
        uint32_t p = 0;
        if (info->is_method && info->recv_sym != SYMBOL_NONE) {
            fn->params[p++] = l->check->names.symbols.items[info->recv_sym].slot.index;
        }
        node_list_t pnodes = ast_kids(l->check->ast, info->node);
        for (uint32_t i = 0; i < pnodes.len && p < inst->key.nargs; i++) {
            symbol_id_t sym_id = l->check->names.symbol_of[pnodes.items[i]];
            if (sym_id == SYMBOL_NONE) {
                continue;
            }
            fn->params[p++] = l->check->names.symbols.items[sym_id].slot.index;
        }
        fn->nparams = p;
    }

    l->cur_bb = lw_new_block(l, "entry");
    node_id_t body_id = l->is_main ? 0 : info->body;
    uint32_t body_scope = body_id < l->check->ast->nodes.len
                              ? l->check->names.scope_of[body_id]
                              : UINT32_MAX;
    bool pushed = false;
    if (body_scope != UINT32_MAX) {
        if (!array_push(l->arena, &l->scope_stack, body_scope)) {
            l->oom = true;
            return;
        }
        lw_emit_scope_enter(l, body_scope);
        pushed = true;
    }
    if (l->is_main && l->check->names.mods != nullptr) {
        const module_graph_t *mods = l->check->names.mods;
        for (uint32_t ti = 0; ti < mods->ntopo && !l->oom && l->error == nullptr; ti++) {
            module_id_t mi = mods->topo_order[ti];
            const xo_module_t *mod = &mods->modules.items[mi];
            if (mod->is_entry || mod->is_virtual_runtime) {
                continue;
            }
            lw_lower_stmts(l, mod->file_node);
            if (lw_cur_terminated(l)) {
                break;
            }
        }
    }
    if (!lw_cur_terminated(l)) {
        lw_lower_stmts(l, body_id);
    }
    if (l->oom || l->error != nullptr) {
        return;
    }

    if (!lw_cur_terminated(l)) {
        if (inst->return_type == TYPE_UNIT) {
            if (pushed) {
                lw_emit_scope_exit(l, body_scope);
            }
            lw_emit_ret(l, IR_VAL_NONE);
        } else if (info->is_method && info->falls_off && info->recv_sym != SYMBOL_NONE) {
            /* Plain method falling off the end returns its receiver `.` before leaving scope. */
            ir_val_t self = lw_load_receiver(l, info->shape);
            if (pushed) {
                lw_emit_scope_exit(l, body_scope);
            }
            lw_emit_ret(l, self);
        } else {
            if (pushed) {
                lw_emit_scope_exit(l, body_scope);
            }
            lw_emit_unreachable(l);
        }
    }
    if (pushed) {
        l->scope_stack.len--;
    }

    finalize_fn(l);
}

ir_module_t ir_lower(arena_t *arena, const check_t *check) {
    ir_module_t mod = {0};
    if (arena == nullptr || check == nullptr || check->oom || check->has_errors ||
        check->instances.len == 0) {
        if (arena != nullptr) {
            mod.error = "cannot lower an unchecked or erroneous program";
        }
        return mod;
    }

    type_table_t *types_copy = arena_new(arena, type_table_t);
    shape_info_array_t *shapes_copy = arena_new(arena, shape_info_array_t);
    if (types_copy == nullptr || shapes_copy == nullptr) {
        mod.oom = true;
        return mod;
    }
    *types_copy = check->types;
    *shapes_copy = check->names.shapes;

    mod.arena = arena;
    mod.types = types_copy;
    mod.shapes = shapes_copy;
    mod.shape_field_types = check->shape_field_types;
    map_init(&mod.str_map, arena);

    size_t ninst = check->instances.len;
    if (!array_reserve(arena, &mod.fns, ninst)) {
        mod.oom = true;
        return mod;
    }
    for (size_t i = 0; i < ninst; i++) {
        ir_fn_t empty = {0};
        (void)array_push(arena, &mod.fns, empty);
    }

    lower_t l = {
        .arena = arena,
        .check = check,
        .mod = &mod,
    };
    for (size_t i = 0; i < ninst && !l.oom && l.error == nullptr; i++) {
        lower_fn(&l, check->instances.items[i], &mod.fns.items[i]);
    }

    if (l.oom) {
        mod.oom = true;
        return mod;
    }
    if (l.error != nullptr) {
        mod.error = l.error;
        return mod;
    }
    mod.ok = true;
    return mod;
}
