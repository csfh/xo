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

/* Active enclosing loop targets and scope stack depth outside its body. */
typedef struct loop_ctx_t {
    ir_block_id_t continue_bb;
    ir_block_id_t break_bb;
    uint32_t scope_depth;
    bool has_break;
} loop_ctx_t;

typedef array_t(loop_ctx_t) loop_stack_t;

/* Temporary per-block builder state during one function's lowering. */
typedef struct blk_build_t {
    const char *label;
    ir_inst_array_t insts;
    ir_term_t term;
    bool has_term;
} blk_build_t;

typedef array_t(blk_build_t) blk_build_array_t;

/* Module-wide lowering state. */
typedef struct lower_t {
    arena_t *arena;
    const check_t *check;
    ir_module_t *mod;

    /* Current function being lowered. */
    const fn_instance_t *inst;
    const fn_info_t *info;
    ir_fn_t *fn;
    bool is_main;

    blk_build_array_t blocks;
    ir_block_id_t cur_bb;
    array_t(uint32_t) scope_stack;
    loop_stack_t loops;

    bool oom;
    const char *error;
} lower_t;

/* Records the first non-OOM lowering error message into `arena`. */
[[gnu::format(printf, 2, 3)]]
static void fail(lower_t *l, const char *fmt, ...) {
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
static uint32_t intern_string(lower_t *l, str_t s) {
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
static ir_block_id_t new_block(lower_t *l, const char *label) {
    ir_block_id_t id = (ir_block_id_t)l->blocks.len;
    blk_build_t bb = {.label = label};
    if (!array_push(l->arena, &l->blocks, bb)) {
        l->oom = true;
        return 0;
    }
    return id;
}

static bool cur_terminated(const lower_t *l) {
    if (l->cur_bb >= l->blocks.len) {
        return true;
    }
    return l->blocks.items[l->cur_bb].has_term;
}

static ir_val_t alloc_val(lower_t *l) {
    return l->fn->nvalues++;
}

/* Appends `in` to the current block (assigning `in.result` when value-yielding). */
static ir_val_t emit_inst(lower_t *l, ir_inst_t in, bool yields_value) {
    if (l->oom || l->error != nullptr || l->cur_bb >= l->blocks.len) {
        return IR_VAL_NONE;
    }
    if (yields_value) {
        in.result = alloc_val(l);
    } else {
        in.result = IR_VAL_NONE;
    }
    if (!array_push(l->arena, &l->blocks.items[l->cur_bb].insts, in)) {
        l->oom = true;
        return IR_VAL_NONE;
    }
    return in.result;
}

static void emit_scope_enter(lower_t *l, uint32_t scope_id) {
    ir_inst_t in = {
        .op = IR_SCOPE_ENTER,
        .tok_op = TOK_EOF,
        .type = TYPE_UNIT,
        .aux_type = TYPE_NONE,
        .scope_id = scope_id,
    };
    (void)emit_inst(l, in, false);
}

static void emit_scope_exit(lower_t *l, uint32_t scope_id) {
    ir_inst_t in = {
        .op = IR_SCOPE_EXIT,
        .tok_op = TOK_EOF,
        .type = TYPE_UNIT,
        .aux_type = TYPE_NONE,
        .scope_id = scope_id,
    };
    (void)emit_inst(l, in, false);
}

/* Emits scope exits down to `target_depth` without mutating `l->scope_stack`. */
static void emit_unwind_scopes(lower_t *l, uint32_t target_depth) {
    for (size_t i = l->scope_stack.len; i > target_depth; i--) {
        emit_scope_exit(l, l->scope_stack.items[i - 1]);
    }
}

static void set_term(lower_t *l, ir_term_t term) {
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

static void emit_br(lower_t *l, ir_block_id_t target) {
    set_term(l, (ir_term_t){.kind = IR_TERM_BR, .cond = IR_VAL_NONE, .ret_val = IR_VAL_NONE,
                            .target = target});
}

static void emit_cond_br(lower_t *l, ir_val_t cond, ir_block_id_t then_bb, ir_block_id_t else_bb) {
    set_term(l, (ir_term_t){.kind = IR_TERM_COND_BR, .cond = cond, .ret_val = IR_VAL_NONE,
                            .target = then_bb, .else_bb = else_bb});
}

static void emit_ret(lower_t *l, ir_val_t val) {
    set_term(l, (ir_term_t){.kind = IR_TERM_RET, .cond = IR_VAL_NONE, .ret_val = val});
}

static void emit_unreachable(lower_t *l) {
    set_term(l, (ir_term_t){.kind = IR_TERM_UNREACHABLE, .cond = IR_VAL_NONE,
                            .ret_val = IR_VAL_NONE});
}

/* Allocates a hidden temporary frame slot (used for short-circuit `&&` / `||`). */
static ir_slot_id_t alloc_temp_slot(lower_t *l, type_id_t ty) {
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

static ir_val_t emit_load_slot(lower_t *l, ir_slot_id_t slot, type_id_t ty) {
    ir_inst_t in = {
        .op = IR_LOAD_SLOT,
        .tok_op = TOK_EOF,
        .type = ty,
        .aux_type = TYPE_NONE,
        .slot_op = {.slot = slot, .val = IR_VAL_NONE},
    };
    return emit_inst(l, in, true);
}

static void emit_store_slot(lower_t *l, ir_slot_id_t slot, ir_val_t val) {
    ir_inst_t in = {
        .op = IR_STORE_SLOT,
        .tok_op = TOK_EOF,
        .type = TYPE_UNIT,
        .aux_type = TYPE_NONE,
        .slot_op = {.slot = slot, .val = val},
    };
    (void)emit_inst(l, in, false);
}

static ir_val_t emit_const_bool(lower_t *l, bool b) {
    ir_inst_t in = {
        .op = IR_CONST_BOOL,
        .tok_op = TOK_EOF,
        .type = TYPE_BOOL,
        .aux_type = TYPE_NONE,
        .bval = b,
    };
    return emit_inst(l, in, true);
}

static ir_val_t emit_const_fn(lower_t *l, type_id_t fn_ty) {
    ir_inst_t in = {
        .op = IR_CONST_FN,
        .tok_op = TOK_EOF,
        .type = fn_ty,
        .aux_type = TYPE_NONE,
    };
    return emit_inst(l, in, true);
}

static ir_val_t emit_binop(lower_t *l, token_kind_t op, type_id_t op_ty, type_id_t res_ty,
                           ir_val_t lhs, ir_val_t rhs) {
    ir_inst_t in = {
        .op = IR_BINOP,
        .tok_op = op,
        .type = res_ty,
        .aux_type = op_ty,
        .binop = {.lhs = lhs, .rhs = rhs},
    };
    return emit_inst(l, in, true);
}

static ir_val_t emit_unop(lower_t *l, token_kind_t op, type_id_t ty, ir_val_t operand) {
    ir_inst_t in = {
        .op = IR_UNOP,
        .tok_op = op,
        .type = ty,
        .aux_type = TYPE_NONE,
        .unop = {.operand = operand},
    };
    return emit_inst(l, in, true);
}

static ir_val_t emit_field_get(lower_t *l, ir_val_t base, shape_id_t sid, uint32_t field_index,
                               type_id_t field_ty) {
    ir_inst_t in = {
        .op = IR_FIELD_GET,
        .tok_op = TOK_EOF,
        .type = field_ty,
        .aux_type = TYPE_NONE,
        .field_get = {.base = base, .shape = sid, .field_index = field_index},
    };
    return emit_inst(l, in, true);
}

/* True when `node` is an untagged integer literal, optionally wrapped in `(...)` or `-`. */
static bool is_int_literal_expr(const ast_t *ast, node_id_t id) {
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
static bool is_negated_number(const ast_t *ast, node_id_t id, node_id_t *lit_out) {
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
static ir_val_t lower_literal(lower_t *l, node_id_t lit_id, bool negated, type_id_t ty) {
    literal_val_t val = {0};
    literal_status_t st = type_eval_literal(l->check->ast, lit_id, negated,
                                            type_is_int(ty) ? ty : TYPE_NONE, &val);
    if (st != LITERAL_OK) {
        fail(l, "failed to evaluate literal at node #%" PRIu32 " (status %d)", lit_id, (int)st);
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
        return emit_inst(l, in, true);
    }
    ir_inst_t in = {
        .op = IR_CONST_INT,
        .tok_op = TOK_EOF,
        .type = ty,
        .aux_type = TYPE_NONE,
        .ival = val.u,
    };
    return emit_inst(l, in, true);
}

/* Decodes an AST_STRING literal, interns it in the module pool, and emits IR_CONST_STR. */
static ir_val_t lower_str_literal(lower_t *l, node_id_t id) {
    str_t decoded = {0};
    string_status_t st = type_decode_string(l->arena, l->check->ast, id, &decoded);
    if (st == STRING_OOM) {
        l->oom = true;
        return IR_VAL_NONE;
    }
    if (st != STRING_OK) {
        fail(l, "failed to decode string literal at node #%" PRIu32 " (status %d)", id, (int)st);
        return IR_VAL_NONE;
    }
    uint32_t str_id = intern_string(l, decoded);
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
    return emit_inst(l, in, true);
}

/* Computes the type of a `#` constant expression directly from the AST. */
static type_id_t const_expr_type(lower_t *l, node_id_t id, type_id_t int_hint) {
    const ast_t *ast = l->check->ast;
    const ast_node_t *node = ast_get(ast, id);
    if (node == nullptr) {
        return TYPE_NONE;
    }
    switch (node->kind) {
    case AST_TRUE:
    case AST_FALSE:
        return TYPE_BOOL;
    case AST_STRING:
        return TYPE_STR;
    case AST_NUMBER:
    case AST_TAGGED: {
        if (node->kind == AST_NUMBER && type_is_int_literal(ast, id) && type_is_int(int_hint)) {
            return int_hint;
        }
        type_id_t ty = TYPE_ERROR;
        if (type_check_literal(ast, id, false, &ty) == LITERAL_OK) {
            return ty;
        }
        return TYPE_NONE;
    }
    case AST_GROUP:
        return const_expr_type(l, node->a, int_hint);
    case AST_UNARY: {
        node_id_t lit = NODE_NONE;
        if (is_negated_number(ast, id, &lit)) {
            if (type_is_int_literal(ast, lit) && type_is_int(int_hint)) {
                return int_hint;
            }
            type_id_t ty = TYPE_ERROR;
            if (type_check_literal(ast, lit, true, &ty) == LITERAL_OK) {
                return ty;
            }
            return TYPE_NONE;
        }
        if (node->op == TOK_BANG) {
            return TYPE_BOOL;
        }
        return const_expr_type(l, node->a, int_hint);
    }
    case AST_CAST:
        return type_from_width_name(ast_node_text(ast, node->a));
    case AST_BINARY: {
        token_kind_t op = (token_kind_t)node->op;
        if (op == TOK_AMP_AMP || op == TOK_PIPE_PIPE || op == TOK_LT || op == TOK_LT_EQ ||
            op == TOK_GT || op == TOK_GT_EQ || op == TOK_EQ_EQ || op == TOK_BANG_EQ ||
            op == TOK_EQ_EQ_EQ || op == TOK_BANG_EQ_EQ) {
            return TYPE_BOOL;
        }
        bool lit_l = is_int_literal_expr(ast, node->a);
        bool lit_r = is_int_literal_expr(ast, node->b);
        if (lit_l != lit_r) {
            type_id_t other = const_expr_type(l, lit_l ? node->b : node->a, TYPE_NONE);
            return type_is_int(other) ? other : const_expr_type(l, lit_l ? node->a : node->b, TYPE_NONE);
        }
        return const_expr_type(l, node->a, int_hint);
    }
    case AST_IDENT: {
        symbol_id_t sym_id = l->check->names.symbol_of[id];
        if (sym_id == SYMBOL_NONE) {
            return TYPE_NONE;
        }
        const symbol_t *sym = &l->check->names.symbols.items[sym_id];
        if (sym->fn_value != NODE_NONE) {
            return TYPE_NONE;
        }
        const ast_node_t *decl = ast_get(ast, sym->decl);
        if (decl == nullptr || decl->kind != AST_BIND_ITEM) {
            return TYPE_NONE;
        }
        return const_expr_type(l, decl->b, TYPE_NONE);
    }
    default:
        return TYPE_NONE;
    }
}

/* Lowers a `#` constant expression (or shape field default) into IR. */
static ir_val_t lower_const_expr(lower_t *l, node_id_t id, type_id_t int_hint, type_id_t *ty_out);

/* Lowers short-circuiting `&&` / `||` over constant expressions using a temp bool slot. */
static ir_val_t lower_const_logical(lower_t *l, node_id_t left_id, node_id_t right_id,
                                    bool is_and) {
    type_id_t dummy = TYPE_NONE;
    ir_val_t lhs = lower_const_expr(l, left_id, TYPE_NONE, &dummy);
    if (l->oom || l->error != nullptr) {
        return IR_VAL_NONE;
    }
    ir_slot_id_t tmp = alloc_temp_slot(l, TYPE_BOOL);
    ir_block_id_t short_bb = new_block(l, is_and ? "and.short" : "or.short");
    ir_block_id_t rhs_bb = new_block(l, is_and ? "and.rhs" : "or.rhs");
    ir_block_id_t end_bb = new_block(l, is_and ? "and.end" : "or.end");
    if (is_and) {
        emit_cond_br(l, lhs, rhs_bb, short_bb);
    } else {
        emit_cond_br(l, lhs, short_bb, rhs_bb);
    }

    l->cur_bb = short_bb;
    ir_val_t sv = emit_const_bool(l, !is_and);
    emit_store_slot(l, tmp, sv);
    emit_br(l, end_bb);

    l->cur_bb = rhs_bb;
    ir_val_t rhs = lower_const_expr(l, right_id, TYPE_NONE, &dummy);
    emit_store_slot(l, tmp, rhs);
    emit_br(l, end_bb);

    l->cur_bb = end_bb;
    return emit_load_slot(l, tmp, TYPE_BOOL);
}

static ir_val_t lower_const_expr(lower_t *l, node_id_t id, type_id_t int_hint, type_id_t *ty_out) {
    const ast_t *ast = l->check->ast;
    const ast_node_t *node = ast_get(ast, id);
    if (node == nullptr) {
        fail(l, "invalid constant node #%" PRIu32, id);
        return IR_VAL_NONE;
    }
    switch (node->kind) {
    case AST_TRUE:
        if (ty_out != nullptr) {
            *ty_out = TYPE_BOOL;
        }
        return emit_const_bool(l, true);
    case AST_FALSE:
        if (ty_out != nullptr) {
            *ty_out = TYPE_BOOL;
        }
        return emit_const_bool(l, false);
    case AST_STRING:
        if (ty_out != nullptr) {
            *ty_out = TYPE_STR;
        }
        return lower_str_literal(l, id);
    case AST_NUMBER:
    case AST_TAGGED: {
        type_id_t ty = const_expr_type(l, id, int_hint);
        if (ty_out != nullptr) {
            *ty_out = ty;
        }
        return lower_literal(l, id, false, ty);
    }
    case AST_GROUP:
        return lower_const_expr(l, node->a, int_hint, ty_out);
    case AST_UNARY: {
        node_id_t lit = NODE_NONE;
        if (is_negated_number(ast, id, &lit)) {
            type_id_t ty = const_expr_type(l, id, int_hint);
            if (ty_out != nullptr) {
                *ty_out = ty;
            }
            return lower_literal(l, lit, true, ty);
        }
        type_id_t op_ty = TYPE_NONE;
        ir_val_t operand = lower_const_expr(l, node->a, int_hint, &op_ty);
        if (l->oom || l->error != nullptr) {
            return IR_VAL_NONE;
        }
        type_id_t res_ty = node->op == TOK_BANG ? TYPE_BOOL : op_ty;
        if (ty_out != nullptr) {
            *ty_out = res_ty;
        }
        return emit_unop(l, (token_kind_t)node->op, res_ty, operand);
    }
    case AST_CAST: {
        type_id_t dst = type_from_width_name(ast_node_text(ast, node->a));
        type_id_t src = TYPE_NONE;
        ir_val_t operand = lower_const_expr(l, node->b, TYPE_NONE, &src);
        if (l->oom || l->error != nullptr) {
            return IR_VAL_NONE;
        }
        if (ty_out != nullptr) {
            *ty_out = dst;
        }
        ir_inst_t in = {
            .op = IR_CAST,
            .tok_op = TOK_EOF,
            .type = dst,
            .aux_type = src,
            .unop = {.operand = operand},
        };
        return emit_inst(l, in, true);
    }
    case AST_BINARY: {
        token_kind_t op = (token_kind_t)node->op;
        if (op == TOK_AMP_AMP || op == TOK_PIPE_PIPE) {
            if (ty_out != nullptr) {
                *ty_out = TYPE_BOOL;
            }
            return lower_const_logical(l, node->a, node->b, op == TOK_AMP_AMP);
        }
        bool lit_l = is_int_literal_expr(ast, node->a);
        bool lit_r = is_int_literal_expr(ast, node->b);
        type_id_t op_ty = TYPE_NONE;
        ir_val_t lhs = IR_VAL_NONE;
        ir_val_t rhs = IR_VAL_NONE;
        if (lit_l != lit_r) {
            if (lit_l) {
                rhs = lower_const_expr(l, node->b, TYPE_NONE, &op_ty);
                type_id_t lty = TYPE_NONE;
                lhs = lower_const_expr(l, node->a, type_is_int(op_ty) ? op_ty : TYPE_NONE, &lty);
                if (op_ty == TYPE_NONE) {
                    op_ty = lty;
                }
            } else {
                lhs = lower_const_expr(l, node->a, TYPE_NONE, &op_ty);
                type_id_t rty = TYPE_NONE;
                rhs = lower_const_expr(l, node->b, type_is_int(op_ty) ? op_ty : TYPE_NONE, &rty);
                if (op_ty == TYPE_NONE) {
                    op_ty = rty;
                }
            }
        } else {
            lhs = lower_const_expr(l, node->a, TYPE_NONE, &op_ty);
            type_id_t rty = TYPE_NONE;
            rhs = lower_const_expr(l, node->b, TYPE_NONE, &rty);
        }
        if (l->oom || l->error != nullptr) {
            return IR_VAL_NONE;
        }
        type_id_t res_ty = const_expr_type(l, id, int_hint);
        if (ty_out != nullptr) {
            *ty_out = res_ty;
        }
        return emit_binop(l, op, op_ty, res_ty, lhs, rhs);
    }
    case AST_IDENT: {
        symbol_id_t sym_id = l->check->names.symbol_of[id];
        if (sym_id == SYMBOL_NONE) {
            fail(l, "unresolved constant identifier at node #%" PRIu32, id);
            return IR_VAL_NONE;
        }
        const symbol_t *sym = &l->check->names.symbols.items[sym_id];
        if (sym->fn_value != NODE_NONE) {
            type_id_t fty = check_type_of(l->check, l->inst->id, id);
            if (ty_out != nullptr) {
                *ty_out = fty;
            }
            return emit_const_fn(l, fty);
        }
        const ast_node_t *decl = ast_get(ast, sym->decl);
        if (decl == nullptr || decl->kind != AST_BIND_ITEM) {
            fail(l, "invalid constant declaration at node #%" PRIu32, sym->decl);
            return IR_VAL_NONE;
        }
        return lower_const_expr(l, decl->b, int_hint, ty_out);
    }
    case AST_FUNCTION: {
        type_id_t fty = check_type_of(l->check, l->inst->id, id);
        if (ty_out != nullptr) {
            *ty_out = fty;
        }
        return emit_const_fn(l, fty);
    }
    default:
        fail(l, "unsupported constant node %s (#%" PRIu32 ")", ast_kind_name(node->kind), id);
        return IR_VAL_NONE;
    }
}

static ir_val_t lower_expr(lower_t *l, node_id_t id);

/* Lowers short-circuiting `&&` / `||` into CFG blocks backed by a temp bool slot. */
static ir_val_t lower_logical_binary(lower_t *l, node_id_t left_id, node_id_t right_id,
                                     bool is_and) {
    ir_val_t lhs = lower_expr(l, left_id);
    if (l->oom || l->error != nullptr) {
        return IR_VAL_NONE;
    }
    ir_slot_id_t tmp = alloc_temp_slot(l, TYPE_BOOL);
    ir_block_id_t short_bb = new_block(l, is_and ? "and.short" : "or.short");
    ir_block_id_t rhs_bb = new_block(l, is_and ? "and.rhs" : "or.rhs");
    ir_block_id_t end_bb = new_block(l, is_and ? "and.end" : "or.end");
    if (is_and) {
        emit_cond_br(l, lhs, rhs_bb, short_bb);
    } else {
        emit_cond_br(l, lhs, short_bb, rhs_bb);
    }

    l->cur_bb = short_bb;
    ir_val_t sv = emit_const_bool(l, !is_and);
    emit_store_slot(l, tmp, sv);
    emit_br(l, end_bb);

    l->cur_bb = rhs_bb;
    ir_val_t rhs = lower_expr(l, right_id);
    emit_store_slot(l, tmp, rhs);
    emit_br(l, end_bb);

    l->cur_bb = end_bb;
    return emit_load_slot(l, tmp, TYPE_BOOL);
}

/* Lowers a named shape literal `name{ f: v, ... }`, filling defaults for omitted fields. */
static ir_val_t lower_named_struct(lower_t *l, node_id_t id, const ast_node_t *node, type_id_t ty) {
    shape_id_t sid = l->check->names.shape_of[id];
    if (sid == SHAPE_NONE || (size_t)sid >= l->check->names.shapes.len) {
        fail(l, "missing shape for struct literal #%" PRIu32, id);
        return IR_VAL_NONE;
    }
    const shape_info_t *shape = &l->check->names.shapes.items[sid];
    ir_val_t *field_vals = shape->nfields > 0
                               ? arena_alloc_zeroed(l->arena, shape->nfields * sizeof *field_vals)
                               : nullptr;
    bool *set = shape->nfields > 0 ? arena_alloc_zeroed(l->arena, shape->nfields * sizeof *set)
                                   : nullptr;
    if (shape->nfields > 0 && (field_vals == nullptr || set == nullptr)) {
        l->oom = true;
        return IR_VAL_NONE;
    }

    const ast_node_t *obj = ast_get(l->check->ast, node->b);
    if (obj != nullptr && obj->kind == AST_OBJECT) {
        node_list_t fields = ast_kids(l->check->ast, node->b);
        for (uint32_t i = 0; i < fields.len; i++) {
            const ast_node_t *f = ast_get(l->check->ast, fields.items[i]);
            if (f == nullptr || f->kind != AST_OBJ_FIELD) {
                continue;
            }
            str_t key = ast_node_text(l->check->ast, f->a);
            const shape_member_t *mem = resolve_find_member(&l->check->names, sid, key);
            if (mem == nullptr || mem->kind != MEMBER_FIELD) {
                fail(l, "invalid field '%.*s' in shape '%.*s'", STR_ARG(key),
                     STR_ARG(shape->name));
                return IR_VAL_NONE;
            }
            ir_val_t v = lower_expr(l, f->b);
            if (l->oom || l->error != nullptr) {
                return IR_VAL_NONE;
            }
            field_vals[mem->field_index] = v;
            set[mem->field_index] = true;
        }
    }

    for (size_t i = 0; i < shape->members.len; i++) {
        const shape_member_t *mem = &shape->members.items[i];
        if (mem->kind != MEMBER_FIELD || set[mem->field_index]) {
            continue;
        }
        if (mem->default_expr == NODE_NONE) {
            fail(l, "missing required field '%.*s' in shape '%.*s'", STR_ARG(mem->name),
                 STR_ARG(shape->name));
            return IR_VAL_NONE;
        }
        type_id_t ft = check_field_type(l->check, sid, mem->field_index);
        type_id_t dummy = TYPE_NONE;
        ir_val_t v = lower_const_expr(l, mem->default_expr, type_is_int(ft) ? ft : TYPE_NONE,
                                      &dummy);
        if (l->oom || l->error != nullptr) {
            return IR_VAL_NONE;
        }
        field_vals[mem->field_index] = v;
    }

    uint32_t arg_start = (uint32_t)l->fn->args.len;
    for (uint32_t f = 0; f < shape->nfields; f++) {
        if (!array_push(l->arena, &l->fn->args, field_vals[f])) {
            l->oom = true;
            return IR_VAL_NONE;
        }
    }
    ir_inst_t in = {
        .op = IR_STRUCT_INIT,
        .tok_op = TOK_EOF,
        .type = ty,
        .aux_type = TYPE_NONE,
        .struct_init = {.shape = sid, .arg_start = arg_start, .arg_count = shape->nfields},
    };
    return emit_inst(l, in, true);
}

static bool is_fn_type(const lower_t *l, type_id_t id) {
    const type_t *t = type_get(&l->check->types, id);
    return t != nullptr && t->kind == TYPE_KIND_FN;
}

static ir_val_t load_receiver(lower_t *l, shape_id_t sid) {
    if (!l->info->is_method || l->info->recv_sym == SYMBOL_NONE) {
        fail(l, "receiver used outside method in instance %" PRIu32, l->inst->id);
        return IR_VAL_NONE;
    }
    const symbol_t *rsym = &l->check->names.symbols.items[l->info->recv_sym];
    if (rsym->slot.index >= l->inst->nslots) {
        fail(l, "missing receiver slot in instance %" PRIu32, l->inst->id);
        return IR_VAL_NONE;
    }
    type_id_t rty = l->inst->slot_types[rsym->slot.index];
    (void)sid;
    return emit_load_slot(l, rsym->slot.index, rty);
}

static ir_val_t lower_expr(lower_t *l, node_id_t id) {
    const ast_t *ast = l->check->ast;
    const ast_node_t *node = ast_get(ast, id);
    if (node == nullptr) {
        fail(l, "missing AST node #%" PRIu32, id);
        return IR_VAL_NONE;
    }
    type_id_t ty = check_type_of(l->check, l->inst->id, id);
    if (ty == TYPE_NONE || type_is_sentinel(ty)) {
        fail(l, "missing checked type for %s (#%" PRIu32 ") in instance %" PRIu32,
             ast_kind_name(node->kind), id, l->inst->id);
        return IR_VAL_NONE;
    }

    switch (node->kind) {
    case AST_NUMBER:
    case AST_TAGGED:
        return lower_literal(l, id, false, ty);
    case AST_TRUE:
        return emit_const_bool(l, true);
    case AST_FALSE:
        return emit_const_bool(l, false);
    case AST_STRING:
        return lower_str_literal(l, id);
    case AST_GROUP:
        return lower_expr(l, node->a);
    case AST_FUNCTION:
        return emit_const_fn(l, ty);
    case AST_IDENT: {
        symbol_id_t sym_id = check_symbol_of(l->check, l->inst->id, id);
        if (sym_id == SYMBOL_NONE) {
            fail(l, "missing symbol for ident #%" PRIu32, id);
            return IR_VAL_NONE;
        }
        const symbol_t *sym = &l->check->names.symbols.items[sym_id];
        if (sym->fn_value != NODE_NONE || is_fn_type(l, ty)) {
            return emit_const_fn(l, ty);
        }
        if (sym->kind == BIND_HASH &&
            (l->check->names.flags[sym->decl] & RESOLVE_F_CONSTANT) != 0) {
            const ast_node_t *decl = ast_get(ast, sym->decl);
            if (decl == nullptr || decl->kind != AST_BIND_ITEM) {
                fail(l, "invalid '#' constant declaration #%" PRIu32, sym->decl);
                return IR_VAL_NONE;
            }
            type_id_t dummy = TYPE_NONE;
            return lower_const_expr(l, decl->b, TYPE_NONE, &dummy);
        }
        if (sym->fn != l->inst->key.fn.node || sym->slot.index >= l->inst->nslots) {
            fail(l, "missing slot %" PRIu32 " for symbol %" PRIu32 " in instance %" PRIu32,
                 sym->slot.index, sym_id, l->inst->id);
            return IR_VAL_NONE;
        }
        return emit_load_slot(l, sym->slot.index, ty);
    }
    case AST_UNARY: {
        node_id_t lit = NODE_NONE;
        if (is_negated_number(ast, id, &lit)) {
            return lower_literal(l, lit, true, ty);
        }
        ir_val_t operand = lower_expr(l, node->a);
        if (l->oom || l->error != nullptr) {
            return IR_VAL_NONE;
        }
        return emit_unop(l, (token_kind_t)node->op, ty, operand);
    }
    case AST_BINARY: {
        token_kind_t op = (token_kind_t)node->op;
        if (op == TOK_AMP_AMP || op == TOK_PIPE_PIPE) {
            return lower_logical_binary(l, node->a, node->b, op == TOK_AMP_AMP);
        }
        ir_val_t lhs = lower_expr(l, node->a);
        ir_val_t rhs = lower_expr(l, node->b);
        if (l->oom || l->error != nullptr) {
            return IR_VAL_NONE;
        }
        type_id_t op_ty = check_type_of(l->check, l->inst->id, node->a);
        return emit_binop(l, op, op_ty, ty, lhs, rhs);
    }
    case AST_CAST: {
        ir_val_t operand = lower_expr(l, node->b);
        if (l->oom || l->error != nullptr) {
            return IR_VAL_NONE;
        }
        type_id_t src = check_type_of(l->check, l->inst->id, node->b);
        ir_inst_t in = {
            .op = IR_CAST,
            .tok_op = TOK_EOF,
            .type = ty,
            .aux_type = src,
            .unop = {.operand = operand},
        };
        return emit_inst(l, in, true);
    }
    case AST_NAMED_STRUCT:
        return lower_named_struct(l, id, node, ty);
    case AST_FIELD: {
        ir_val_t base = lower_expr(l, node->a);
        if (l->oom || l->error != nullptr) {
            return IR_VAL_NONE;
        }
        type_id_t base_ty = check_type_of(l->check, l->inst->id, node->a);
        shape_id_t sid = type_shape_id(&l->check->types, base_ty);
        str_t fname = ast_node_text(ast, node->b);
        const shape_member_t *mem = resolve_find_member(&l->check->names, sid, fname);
        if (mem == nullptr || mem->kind != MEMBER_FIELD) {
            fail(l, "missing field '%.*s' at node #%" PRIu32, STR_ARG(fname), id);
            return IR_VAL_NONE;
        }
        return emit_field_get(l, base, sid, mem->field_index, ty);
    }
    case AST_RECEIVER: {
        shape_id_t sid = l->check->names.shape_of[id];
        ir_val_t self = load_receiver(l, sid);
        if (l->oom || l->error != nullptr || node->a == NODE_NONE) {
            return self;
        }
        str_t fname = ast_node_text(ast, node->a);
        const shape_member_t *mem = resolve_find_member(&l->check->names, sid, fname);
        if (mem == nullptr || mem->kind != MEMBER_FIELD) {
            fail(l, "missing receiver field '%.*s' at node #%" PRIu32, STR_ARG(fname), id);
            return IR_VAL_NONE;
        }
        return emit_field_get(l, self, sid, mem->field_index, ty);
    }
    case AST_CALL: {
        if ((l->check->names.flags[id] & RESOLVE_F_BUILTIN_PRINT) != 0) {
            node_list_t arg_nodes = ast_kids(ast, id);
            if (arg_nodes.len != 1) {
                fail(l, "invalid arity for builtin print");
                return IR_VAL_NONE;
            }
            ir_val_t arg = lower_expr(l, arg_nodes.items[0]);
            if (l->oom || l->error != nullptr) {
                return IR_VAL_NONE;
            }
            type_id_t aty = check_type_of(l->check, l->inst->id, arg_nodes.items[0]);
            ir_inst_t in = {
                .op = IR_PRINT,
                .tok_op = TOK_EOF,
                .type = TYPE_UNIT,
                .aux_type = aty,
                .unop = {.operand = arg},
            };
            (void)emit_inst(l, in, false);
            return IR_VAL_NONE;
        }
        instance_id_t target = check_call_target(l->check, l->inst->id, id);
        if (target == INSTANCE_NONE || target >= l->check->instances.len) {
            fail(l, "missing call target for call #%" PRIu32 " in instance %" PRIu32,
                 id, l->inst->id);
            return IR_VAL_NONE;
        }
        const ast_node_t *callee = ast_get(ast, node->a);
        bool is_method = callee != nullptr &&
                         (callee->kind == AST_FIELD ||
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
                vals[0] = load_receiver(l, l->check->names.shape_of[node->a]);
            } else {
                vals[0] = lower_expr(l, callee->a);
            }
            base = 1;
        }
        for (uint32_t i = 0; i < arg_nodes.len; i++) {
            vals[base + i] = lower_expr(l, arg_nodes.items[i]);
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
        return emit_inst(l, in, true);
    }
    default:
        fail(l, "unsupported expression %s (#%" PRIu32 ")", ast_kind_name(node->kind), id);
        return IR_VAL_NONE;
    }
}

static void store_symbol(lower_t *l, symbol_id_t sym_id, ir_val_t val) {
    if (sym_id == SYMBOL_NONE || sym_id >= l->check->names.symbols.len) {
        fail(l, "invalid symbol %" PRIu32 " for store", sym_id);
        return;
    }
    const symbol_t *sym = &l->check->names.symbols.items[sym_id];
    if (sym->fn != l->inst->key.fn.node || sym->slot.index >= l->inst->nslots) {
        fail(l, "slot out of range for symbol %" PRIu32, sym_id);
        return;
    }
    type_id_t st = l->inst->slot_types[sym->slot.index];
    if (st == TYPE_NONE || st == TYPE_UNIT || type_is_sentinel(st)) {
        return;
    }
    emit_store_slot(l, sym->slot.index, val);
}

static void lower_block(lower_t *l, node_id_t block_id);

/* Lowers a contiguous `?` / `: cond` / `:` chain starting at `stmts[start]`. */
static uint32_t lower_if_chain(lower_t *l, node_list_t stmts, uint32_t start) {
    const ast_t *ast = l->check->ast;
    uint32_t end = start + 1;
    while (end < stmts.len) {
        if ((l->check->names.flags[stmts.items[end]] & RESOLVE_F_UNREACHABLE) != 0) {
            break;
        }
        const ast_node_t *next = ast_get(ast, stmts.items[end]);
        if (next == nullptr || next->kind != AST_ELSE) {
            break;
        }
        end++;
    }

    ir_block_id_t merge_bb = new_block(l, "if.end");
    bool merge_reachable = false;
    bool fell_through = true;

    for (uint32_t i = start; i < end && !l->oom && l->error == nullptr; i++) {
        const ast_node_t *branch = ast_get(ast, stmts.items[i]);
        if (branch->a != NODE_NONE) {
            ir_val_t cond = lower_expr(l, branch->a);
            if (l->oom || l->error != nullptr) {
                return end;
            }
            ir_block_id_t then_bb = new_block(l, "if.then");
            ir_block_id_t next_bb = new_block(l, "if.next");
            emit_cond_br(l, cond, then_bb, next_bb);

            l->cur_bb = then_bb;
            lower_block(l, branch->b);
            if (!cur_terminated(l)) {
                emit_br(l, merge_bb);
                merge_reachable = true;
            }
            l->cur_bb = next_bb;
        } else {
            lower_block(l, branch->b);
            if (!cur_terminated(l)) {
                emit_br(l, merge_bb);
                merge_reachable = true;
            }
            fell_through = false;
            break;
        }
    }

    if (fell_through && !cur_terminated(l)) {
        emit_br(l, merge_bb);
        merge_reachable = true;
    }

    if (merge_reachable) {
        l->cur_bb = merge_bb;
    }
    return end;
}

/* Lowers a `*` loop (infinite or conditional). */
static void lower_loop(lower_t *l, const ast_node_t *node) {
    bool has_cond = node->b != NODE_NONE;
    ir_block_id_t cond_bb = has_cond ? new_block(l, "loop.cond") : 0;
    ir_block_id_t body_bb = new_block(l, "loop.body");
    ir_block_id_t exit_bb = new_block(l, "loop.end");

    if (has_cond) {
        emit_br(l, cond_bb);
        l->cur_bb = cond_bb;
        ir_val_t cond = lower_expr(l, node->b);
        if (l->oom || l->error != nullptr) {
            return;
        }
        emit_cond_br(l, cond, body_bb, exit_bb);
    } else {
        emit_br(l, body_bb);
    }

    loop_ctx_t ctx = {
        .continue_bb = has_cond ? cond_bb : body_bb,
        .break_bb = exit_bb,
        .scope_depth = (uint32_t)l->scope_stack.len,
        .has_break = has_cond,
    };
    if (!array_push(l->arena, &l->loops, ctx)) {
        l->oom = true;
        return;
    }

    l->cur_bb = body_bb;
    lower_block(l, node->c);
    if (!cur_terminated(l)) {
        emit_br(l, ctx.continue_bb);
    }

    bool exit_reachable = l->loops.items[l->loops.len - 1].has_break;
    l->loops.len--;

    if (exit_reachable) {
        l->cur_bb = exit_bb;
    }
}

/* Lowers a `|` match statement. First matching arm wins; `:` is default. */
static void lower_match(lower_t *l, node_id_t id, const ast_node_t *node) {
    const ast_t *ast = l->check->ast;
    type_id_t subj_ty = check_type_of(l->check, l->inst->id, node->a);
    ir_val_t subj = lower_expr(l, node->a);
    if (l->oom || l->error != nullptr) {
        return;
    }

    /* Store the scrutinee in a temp slot so every arm block reloads it locally
     * (xo IR values are block-local and may not cross CFG edges). */
    ir_slot_id_t subj_slot = alloc_temp_slot(l, subj_ty);
    emit_store_slot(l, subj_slot, subj);

    node_list_t arms = ast_kids(ast, id);
    ir_block_id_t merge_bb = new_block(l, "match.end");
    bool merge_reachable = false;
    bool saw_default = false;
    bool saw_true = false;
    bool saw_false = false;

    for (uint32_t i = 0; i < arms.len && !l->oom && l->error == nullptr; i++) {
        node_id_t arm_id = arms.items[i];
        if ((l->check->names.flags[arm_id] & RESOLVE_F_UNREACHABLE) != 0) {
            break;
        }
        const ast_node_t *arm = ast_get(ast, arm_id);
        if (arm == nullptr) {
            continue;
        }

        if (arm->kind == AST_ARM_COLON ||
            (arm->kind == AST_ARM_PIPE && saw_false) ||
            (arm->kind == AST_ARM_FALSE && saw_true)) {
            lower_block(l, arm->a);
            if (!cur_terminated(l)) {
                emit_br(l, merge_bb);
                merge_reachable = true;
            }
            saw_default = true;
            break;
        }

        ir_block_id_t arm_bb = new_block(l, "match.arm");
        ir_block_id_t next_bb = new_block(l, "match.next");

        if (arm->kind == AST_ARM_PIPE || arm->kind == AST_ARM_FALSE) {
            bool want_true = arm->kind == AST_ARM_PIPE;
            if (want_true) {
                saw_true = true;
            } else {
                saw_false = true;
            }
            ir_val_t s = emit_load_slot(l, subj_slot, subj_ty);
            ir_val_t cond = want_true ? s : emit_unop(l, TOK_BANG, TYPE_BOOL, s);
            emit_cond_br(l, cond, arm_bb, next_bb);
        } else if (arm->kind == AST_ARM_COND) {
            node_list_t conds = ast_kids(ast, arm_id);
            for (uint32_t j = 0; j < conds.len; j++) {
                ir_val_t s = emit_load_slot(l, subj_slot, subj_ty);
                ir_val_t cv = lower_expr(l, conds.items[j]);
                if (l->oom || l->error != nullptr) {
                    return;
                }
                ir_val_t eq = emit_binop(l, TOK_EQ_EQ, subj_ty, TYPE_BOOL, s, cv);
                if (j + 1 < conds.len) {
                    ir_block_id_t try_next = new_block(l, "match.or");
                    emit_cond_br(l, eq, arm_bb, try_next);
                    l->cur_bb = try_next;
                } else {
                    emit_cond_br(l, eq, arm_bb, next_bb);
                }
            }
        } else {
            fail(l, "unsupported match arm %s (#%" PRIu32 ")", ast_kind_name(arm->kind), arm_id);
            return;
        }

        l->cur_bb = arm_bb;
        lower_block(l, arm->a);
        if (!cur_terminated(l)) {
            emit_br(l, merge_bb);
            merge_reachable = true;
        }
        l->cur_bb = next_bb;
    }

    if (!saw_default && !cur_terminated(l)) {
        emit_br(l, merge_bb);
        merge_reachable = true;
    }

    if (merge_reachable) {
        l->cur_bb = merge_bb;
    }
}

/* Lowers one `AST_BIND_ITEM` of a `$`, `~`, or `#` statement. */
static void lower_bind_item(lower_t *l, node_id_t item_id) {
    const ast_node_t *item = ast_get(l->check->ast, item_id);
    if (item == nullptr || item->kind != AST_BIND_ITEM) {
        return;
    }
    const ast_node_t *init = ast_get(l->check->ast, item->b);
    if (init == nullptr) {
        fail(l, "bind item #%" PRIu32 " has no initializer", item_id);
        return;
    }
    /* A function literal binds no runtime value. */
    if (init->kind == AST_FUNCTION) {
        return;
    }
    ir_val_t val = lower_expr(l, item->b);
    if (l->oom || l->error != nullptr) {
        return;
    }
    symbol_id_t sym_id = check_symbol_of(l->check, l->inst->id, item_id);
    store_symbol(l, sym_id, val);
}

/* Lowers a field or nested-field assignment (`~ x.f = v`, `~ x.a.b = v`, `~ .f = v`). */
static void lower_field_assign(lower_t *l, const ast_node_t *node) {
    const ast_t *ast = l->check->ast;
    array_t(node_id_t) rev_nodes = {0};
    node_id_t cur_id = node->a;
    const ast_node_t *cur = ast_get(ast, cur_id);
    while (cur != nullptr && cur->kind == AST_FIELD) {
        if (!array_push(l->arena, &rev_nodes, cur_id)) {
            l->oom = true;
            return;
        }
        cur_id = cur->a;
        cur = ast_get(ast, cur_id);
    }
    if (cur == nullptr) {
        fail(l, "missing field assignment target");
        return;
    }

    ir_slot_id_t root_slot = 0;
    shape_id_t sid = SHAPE_NONE;
    array_t(uint32_t) path = {0};

    if (cur->kind == AST_RECEIVER) {
        if (!l->info->is_method || l->info->recv_sym == SYMBOL_NONE) {
            fail(l, "receiver assignment outside method in instance %" PRIu32, l->inst->id);
            return;
        }
        const symbol_t *rsym = &l->check->names.symbols.items[l->info->recv_sym];
        root_slot = rsym->slot.index;
        sid = l->check->names.shape_of[cur_id];
        str_t fname = ast_node_text(ast, cur->a);
        const shape_member_t *mem = resolve_find_member(&l->check->names, sid, fname);
        if (mem == nullptr || mem->kind != MEMBER_FIELD) {
            fail(l, "missing receiver field '%.*s'", STR_ARG(fname));
            return;
        }
        if (!array_push(l->arena, &path, mem->field_index)) {
            l->oom = true;
            return;
        }
        sid = type_shape_id(&l->check->types, check_field_type(l->check, sid, mem->field_index));
    } else if (cur->kind == AST_IDENT) {
        symbol_id_t sym_id = check_symbol_of(l->check, l->inst->id, cur_id);
        if (sym_id == SYMBOL_NONE) {
            fail(l, "missing symbol for field assignment root #%" PRIu32, cur_id);
            return;
        }
        const symbol_t *sym = &l->check->names.symbols.items[sym_id];
        root_slot = sym->slot.index;
        sid = type_shape_id(&l->check->types, l->inst->slot_types[root_slot]);
    } else {
        fail(l, "unsupported field assignment root %s (#%" PRIu32 ")", ast_kind_name(cur->kind),
             cur_id);
        return;
    }

    for (size_t i = rev_nodes.len; i-- > 0;) {
        const ast_node_t *step = ast_get(ast, rev_nodes.items[i]);
        str_t fname = ast_node_text(ast, step->b);
        const shape_member_t *mem = resolve_find_member(&l->check->names, sid, fname);
        if (mem == nullptr || mem->kind != MEMBER_FIELD) {
            fail(l, "missing field '%.*s' in assignment path", STR_ARG(fname));
            return;
        }
        if (!array_push(l->arena, &path, mem->field_index)) {
            l->oom = true;
            return;
        }
        sid = type_shape_id(&l->check->types, check_field_type(l->check, sid, mem->field_index));
    }

    ir_val_t val = lower_expr(l, node->b);
    if (l->oom || l->error != nullptr) {
        return;
    }

    uint32_t path_start = (uint32_t)l->fn->field_paths.len;
    for (size_t i = 0; i < path.len; i++) {
        if (!array_push(l->arena, &l->fn->field_paths, path.items[i])) {
            l->oom = true;
            return;
        }
    }
    ir_inst_t in = {
        .op = IR_FIELD_SET,
        .tok_op = TOK_EOF,
        .type = TYPE_UNIT,
        .aux_type = TYPE_NONE,
        .field_set = {
            .slot = root_slot,
            .path_start = path_start,
            .path_len = (uint32_t)path.len,
            .val = val,
        },
    };
    (void)emit_inst(l, in, false);
}

/* Lowers a `^` return statement, unwinding every active lexical scope first. */
static void lower_return(lower_t *l, const ast_node_t *node) {
    if (node->a == NODE_NONE || l->inst->return_type == TYPE_UNIT) {
        if (node->a != NODE_NONE) {
            (void)lower_expr(l, node->a);
        }
        emit_unwind_scopes(l, 0);
        emit_ret(l, IR_VAL_NONE);
        return;
    }
    ir_val_t val = lower_expr(l, node->a);
    if (l->oom || l->error != nullptr) {
        return;
    }
    emit_unwind_scopes(l, 0);
    emit_ret(l, val);
}

static void lower_stmts(lower_t *l, node_id_t container_id) {
    const ast_t *ast = l->check->ast;
    node_list_t stmts = ast_kids(ast, container_id);
    uint32_t i = 0;
    while (i < stmts.len && !l->oom && l->error == nullptr) {
        node_id_t id = stmts.items[i];
        if ((l->check->names.flags[id] & RESOLVE_F_UNREACHABLE) != 0) {
            break;
        }
        if (cur_terminated(l)) {
            break;
        }
        const ast_node_t *node = ast_get(ast, id);
        if (node == nullptr) {
            i++;
            continue;
        }
        switch (node->kind) {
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
            if (target != nullptr && (target->kind == AST_FIELD || target->kind == AST_RECEIVER)) {
                lower_field_assign(l, node);
                i++;
                break;
            }
            ir_val_t val = lower_expr(l, node->b);
            if (l->oom || l->error != nullptr) {
                return;
            }
            symbol_id_t sym_id = check_symbol_of(l->check, l->inst->id, node->a);
            store_symbol(l, sym_id, val);
            i++;
            break;
        }
        case AST_IF:
            i = lower_if_chain(l, stmts, i);
            break;
        case AST_LOOP:
            lower_loop(l, node);
            i++;
            break;
        case AST_MATCH:
            lower_match(l, id, node);
            i++;
            break;
        case AST_RETURN:
            lower_return(l, node);
            i++;
            break;
        case AST_BREAK: {
            if (l->loops.len == 0) {
                fail(l, "break outside loop at node #%" PRIu32, id);
                return;
            }
            loop_ctx_t *loop = &l->loops.items[l->loops.len - 1];
            loop->has_break = true;
            emit_unwind_scopes(l, loop->scope_depth);
            emit_br(l, loop->break_bb);
            i++;
            break;
        }
        case AST_CONTINUE: {
            if (l->loops.len == 0) {
                fail(l, "continue outside loop at node #%" PRIu32, id);
                return;
            }
            loop_ctx_t *loop = &l->loops.items[l->loops.len - 1];
            emit_unwind_scopes(l, loop->scope_depth);
            emit_br(l, loop->continue_bb);
            i++;
            break;
        }
        case AST_EXPR_STMT:
            (void)lower_expr(l, node->a);
            i++;
            break;
        default:
            fail(l, "unsupported statement %s (#%" PRIu32 ")", ast_kind_name(node->kind), id);
            return;
        }
    }
}

/* Enters `block_id`'s lexical scope (if recorded), lowers its statements, and exits it. */
static void lower_block(lower_t *l, node_id_t block_id) {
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
        emit_scope_enter(l, scope_id);
        pushed = true;
    }

    lower_stmts(l, block_id);

    if (pushed) {
        if (!cur_terminated(l)) {
            emit_scope_exit(l, scope_id);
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

    l->cur_bb = new_block(l, "entry");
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
        emit_scope_enter(l, body_scope);
        pushed = true;
    }
    lower_stmts(l, body_id);
    if (l->oom || l->error != nullptr) {
        return;
    }

    if (!cur_terminated(l)) {
        if (inst->return_type == TYPE_UNIT) {
            if (pushed) {
                emit_scope_exit(l, body_scope);
            }
            emit_ret(l, IR_VAL_NONE);
        } else if (info->is_method && info->falls_off && info->recv_sym != SYMBOL_NONE) {
            /* Plain method falling off the end returns its receiver `.` before leaving scope. */
            ir_val_t self = load_receiver(l, info->shape);
            if (pushed) {
                emit_scope_exit(l, body_scope);
            }
            emit_ret(l, self);
        } else {
            if (pushed) {
                emit_scope_exit(l, body_scope);
            }
            emit_unreachable(l);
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
