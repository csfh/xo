/*
 * ir/verify/verify.c - Structural, type, scope, and region verifier driver
 * for xo IR.
 */

#include "ir/verify/internal.h"

#include <inttypes.h>
#include <stdarg.h>
#include <string.h>

/* Appends a formatted IR verifier diagnostic to `diags`. */
[[gnu::format(printf, 3, 4)]]
void ir_verify_report(arena_t *arena, diag_array_t *diags, const char *fmt, ...) {
    if (diags == nullptr || arena == nullptr) {
        return;
    }
    va_list args;
    va_start(args, fmt);
    va_list copy;
    va_copy(copy, args);
    int len = vsnprintf(nullptr, 0, fmt, copy);
    va_end(copy);
    char *msg = len < 0 ? nullptr : arena_alloc(arena, (size_t)len + 1);
    if (msg != nullptr) {
        vsnprintf(msg, (size_t)len + 1, fmt, args);
    }
    va_end(args);
    if (msg != nullptr) {
        diag_t d = {.line = 1, .col = 1, .message = msg};
        (void)array_push(arena, diags, d);
    }
}

/* True when `op` is a valid IR_BINOP operator for `op_ty`, storing result type in `*res_ty`. */
bool ir_verify_binop_types(const ir_module_t *mod, token_kind_t op, type_id_t op_ty,
                               type_id_t *res_ty) {
    switch (op) {
    case TOK_PLUS:
    case TOK_MINUS:
        if (!type_is_numeric(op_ty) && op_ty != TYPE_DURATION) {
            return false;
        }
        *res_ty = op_ty;
        return true;
    case TOK_STAR:
    case TOK_SLASH:
        if (!type_is_numeric(op_ty)) {
            return false;
        }
        *res_ty = op_ty;
        return true;
    case TOK_PERCENT:
    case TOK_AMP:
    case TOK_PIPE:
    case TOK_CARET:
    case TOK_LT_LT:
    case TOK_GT_GT:
        if (!type_is_int(op_ty)) {
            return false;
        }
        *res_ty = op_ty;
        return true;
    case TOK_LT:
    case TOK_LT_EQ:
    case TOK_GT:
    case TOK_GT_EQ:
        if (!type_is_numeric(op_ty) && !type_is_str_like(op_ty) && op_ty != TYPE_DURATION) {
            return false;
        }
        *res_ty = TYPE_BOOL;
        return true;
    case TOK_EQ_EQ:
    case TOK_BANG_EQ:
    case TOK_EQ_EQ_EQ:
    case TOK_BANG_EQ_EQ:
        if (!type_is_primitive(op_ty) && !type_is_str_like(op_ty) && op_ty != TYPE_DURATION &&
            !type_is_list(mod->types, op_ty) && !type_is_map(mod->types, op_ty) &&
            !type_is_tuple(mod->types, op_ty) && !type_is_sum(mod->types, op_ty) &&
            !type_is_shape(mod->types, op_ty)) {
            return false;
        }
        *res_ty = TYPE_BOOL;
        return true;
    default:
        (void)mod;
        return false;
    }
}

/* Checks that value `v` is in bounds and was defined earlier in `bb`. */
bool ir_verify_check_val_use(const ir_module_t *mod, const ir_fn_t *fn, ir_block_id_t bb,
                          const ir_block_id_t *def_bb, const type_id_t *val_ty, ir_val_t v,
                          type_id_t want_ty, diag_array_t *diags, const char *ctx_name) {
    if (v >= fn->nvalues || def_bb[v] != bb) {
        ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32 " block %" PRIu32
                  ": %s uses undefined or cross-block value %%%" PRIu32,
                  fn->id, bb, ctx_name, v);
        return false;
    }
    if (want_ty != TYPE_NONE && val_ty[v] != want_ty) {
        char a[32];
        char b[32];
        ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32 " block %" PRIu32
                  ": %s expects %s, got %s (%%%" PRIu32 ")",
                  fn->id, bb, ctx_name, type_name(mod->types, want_ty, a, sizeof a),
                  type_name(mod->types, val_ty[v], b, sizeof b), v);
        return false;
    }
    return true;
}

/* Validates placement enum/scope consistency. */
bool ir_verify_alloc_placement(ir_alloc_kind_t kind, uint32_t scope_id) {
    switch (kind) {
    case IR_ALLOC_NONE:
        return true;
    case IR_ALLOC_REGION:
        return scope_id != UINT32_MAX;
    case IR_ALLOC_RC:
        return scope_id == UINT32_MAX;
    default:
        return false;
    }
}

/* True when `scope_id` appears in `stk[0..len-1]`. */
bool ir_verify_stack_contains(const uint32_t *stk, size_t len, uint32_t scope_id) {
    for (size_t i = 0; i < len; i++) {
        if (stk[i] == scope_id) {
            return true;
        }
    }
    return false;
}

static bool verify_fn(const ir_module_t *mod, const ir_fn_t *fn, diag_array_t *diags) {
    bool ok = true;
    if (fn->blocks.len == 0) {
        ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32 " has no basic blocks", fn->id);
        return false;
    }
    for (uint32_t i = 0; i < fn->nparams; i++) {
        if (fn->params == nullptr || fn->params[i] >= fn->slots.len) {
            ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32 " param %" PRIu32
                      " has invalid slot", fn->id, i);
            ok = false;
        }
    }
    for (size_t s = 0; s < fn->slots.len; s++) {
        const ir_slot_t *sl = &fn->slots.items[s];
        if (!ir_verify_alloc_placement(sl->alloc_kind, sl->alloc_scope)) {
            ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32 " slot %zu"
                      " has invalid alloc placement", fn->id, s);
            ok = false;
        }
    }

    size_t nv = fn->nvalues == 0 ? 1 : fn->nvalues;
    ir_block_id_t *def_bb = arena_alloc(mod->arena, nv * sizeof *def_bb);
    type_id_t *val_ty = arena_alloc(mod->arena, nv * sizeof *val_ty);
    if (def_bb == nullptr || val_ty == nullptr) {
        ir_verify_report(mod->arena, diags, "ir verify: out of memory");
        return false;
    }
    for (size_t i = 0; i < nv; i++) {
        def_bb[i] = UINT32_MAX;
        val_ty[i] = TYPE_NONE;
    }

    /* Validate every block's instructions, def-before-use, types, and terminator. */
    uint32_t seen_values = 0;
    for (uint32_t b = 0; b < fn->blocks.len; b++) {
        const ir_block_t *blk = &fn->blocks.items[b];
        if (blk->first_inst > fn->insts.len || blk->inst_count > fn->insts.len - blk->first_inst) {
            ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32 " block %" PRIu32
                      " instruction range out of bounds", fn->id, b);
            return false;
        }
        for (uint32_t i = 0; i < blk->inst_count; i++) {
            const ir_inst_t *in = &fn->insts.items[blk->first_inst + i];
            if (!ir_verify_inst(mod, fn, b, in, def_bb, val_ty, &seen_values, diags)) {
                ok = false;
            }
        }

        if (!blk->has_term || blk->term.kind == IR_TERM_NONE) {
            ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32 " block %" PRIu32
                      " is missing a terminator", fn->id, b);
            ok = false;
            continue;
        }
        switch (blk->term.kind) {
        case IR_TERM_BR:
            if (blk->term.target >= fn->blocks.len) {
                ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32 " block %" PRIu32
                          " br target %" PRIu32 " out of bounds", fn->id, b, blk->term.target);
                ok = false;
            }
            break;
        case IR_TERM_COND_BR:
            if (!ir_verify_check_val_use(mod, fn, b, def_bb, val_ty, blk->term.cond, TYPE_BOOL, diags,
                               "cond_br")) {
                ok = false;
            }
            if (blk->term.target >= fn->blocks.len || blk->term.else_bb >= fn->blocks.len) {
                ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32 " block %" PRIu32
                          " cond_br target out of bounds", fn->id, b);
                ok = false;
            }
            break;
        case IR_TERM_RET:
            if (fn->return_type == TYPE_UNIT) {
                if (blk->term.ret_val != IR_VAL_NONE) {
                    ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32 " block %" PRIu32
                              " unit function ret must carry no value", fn->id, b);
                    ok = false;
                }
            } else if (!ir_verify_check_val_use(mod, fn, b, def_bb, val_ty, blk->term.ret_val,
                                      fn->return_type, diags, "ret")) {
                ok = false;
            }
            break;
        case IR_TERM_UNREACHABLE:
            break;
        default:
            ok = false;
            break;
        }
    }

    if (seen_values != fn->nvalues) {
        ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32 " declared %" PRIu32
                  " values but defined %" PRIu32, fn->id, fn->nvalues, seen_values);
        ok = false;
    }

    if (ok && !ir_verify_scopes(mod, fn, diags)) {
        ok = false;
    }
    return ok;
}

bool ir_verify(const ir_module_t *mod, diag_array_t *diags) {
    if (mod == nullptr || !mod->ok || mod->oom || mod->fns.len == 0) {
        if (mod != nullptr && mod->arena != nullptr) {
            ir_verify_report(mod->arena, diags, "ir verify: invalid or empty IR module");
        }
        return false;
    }
    bool ok = true;
    for (size_t i = 0; i < mod->fns.len; i++) {
        if (!verify_fn(mod, &mod->fns.items[i], diags)) {
            ok = false;
        }
    }
    return ok;
}
