/*
 * ir/verify/internal.h - Shared helpers for xo IR verification.
 */

#ifndef XO_IR_VERIFY_INTERNAL_H
#define XO_IR_VERIFY_INTERNAL_H

#include "ir/ir.h"

typedef struct scope_snap_t {
    uint32_t *items;
    uint32_t len;
    uint32_t *regions;
    uint32_t rlen;
    bool set;
} scope_snap_t;

[[gnu::format(printf, 3, 4)]]
void ir_verify_report(arena_t *arena, diag_array_t *diags, const char *fmt, ...);

bool ir_verify_binop_types(const ir_module_t *mod, token_kind_t op, type_id_t op_ty,
                           type_id_t *res_ty);
bool ir_verify_check_val_use(const ir_module_t *mod, const ir_fn_t *fn, ir_block_id_t bb,
                             const ir_block_id_t *def_bb, const type_id_t *val_ty, ir_val_t v,
                             type_id_t want_ty, diag_array_t *diags, const char *ctx_name);
bool ir_verify_alloc_placement(ir_alloc_kind_t kind, uint32_t scope_id);
bool ir_verify_stack_contains(const uint32_t *stk, size_t len, uint32_t scope_id);

bool ir_verify_inst_mem(const ir_module_t *mod, const ir_fn_t *fn, ir_block_id_t b,
                        const ir_inst_t *in, const ir_block_id_t *def_bb,
                        const type_id_t *val_ty, diag_array_t *diags,
                        bool *produces_val, bool *ok);
bool ir_verify_inst(const ir_module_t *mod, const ir_fn_t *fn, ir_block_id_t b,
                    const ir_inst_t *in, ir_block_id_t *def_bb, type_id_t *val_ty,
                    uint32_t *seen_values, diag_array_t *diags);
bool ir_verify_scopes(const ir_module_t *mod, const ir_fn_t *fn, diag_array_t *diags);

#endif
