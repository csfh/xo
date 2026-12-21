/*
 * ir/verify/scopes.c - CFG scope and region stack balance verification for
 * xo IR.
 */

#include "ir/verify/internal.h"

#include <inttypes.h>
#include <string.h>

bool ir_verify_scopes(const ir_module_t *mod, const ir_fn_t *fn, diag_array_t *diags) {
    scope_snap_t *entry = arena_alloc_zeroed(mod->arena, fn->blocks.len * sizeof *entry);
    ir_block_id_t *queue = arena_alloc(mod->arena, fn->blocks.len * sizeof *queue);
    array_t(uint32_t) stk = {0};
    array_t(uint32_t) rstk = {0};
    if (entry == nullptr || queue == nullptr) {
        ir_verify_report(mod->arena, diags, "ir verify: out of memory");
        return false;
    }
    entry[0].set = true;
    uint32_t head = 0;
    uint32_t tail = 0;
    queue[tail++] = 0;

    while (head < tail) {
        ir_block_id_t b = queue[head++];
        const ir_block_t *blk = &fn->blocks.items[b];
        stk.len = 0;
        rstk.len = 0;
        if (entry[b].len > 0) {
            if (!array_reserve(mod->arena, &stk, entry[b].len)) {
                ir_verify_report(mod->arena, diags, "ir verify: out of memory");
                return false;
            }
            memcpy(stk.items, entry[b].items, entry[b].len * sizeof(uint32_t));
            stk.len = entry[b].len;
        }
        if (entry[b].rlen > 0) {
            if (!array_reserve(mod->arena, &rstk, entry[b].rlen)) {
                ir_verify_report(mod->arena, diags, "ir verify: out of memory");
                return false;
            }
            memcpy(rstk.items, entry[b].regions, entry[b].rlen * sizeof(uint32_t));
            rstk.len = entry[b].rlen;
        }
        for (uint32_t i = 0; i < blk->inst_count; i++) {
            const ir_inst_t *in = &fn->insts.items[blk->first_inst + i];
            if (in->op == IR_SCOPE_ENTER) {
                if (!array_push(mod->arena, &stk, in->scope_id)) {
                    ir_verify_report(mod->arena, diags, "ir verify: out of memory");
                    return false;
                }
            } else if (in->op == IR_SCOPE_EXIT) {
                if (ir_verify_stack_contains(rstk.items, rstk.len, in->scope_id)) {
                    ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32 " block %" PRIu32
                              " scope.exit %" PRIu32 " before region.exit %" PRIu32,
                              fn->id, b, in->scope_id, in->scope_id);
                    return false;
                }
                if (stk.len == 0 || stk.items[stk.len - 1] != in->scope_id) {
                    ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32 " block %" PRIu32
                              " unbalanced scope.exit %" PRIu32, fn->id, b, in->scope_id);
                    return false;
                }
                stk.len--;
            } else if (in->op == IR_REGION_ENTER) {
                if (!ir_verify_stack_contains(stk.items, stk.len, in->scope_id)) {
                    ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32 " block %" PRIu32
                              " region.enter %" PRIu32 " outside scope %" PRIu32,
                              fn->id, b, in->scope_id, in->scope_id);
                    return false;
                }
                if (ir_verify_stack_contains(rstk.items, rstk.len, in->scope_id)) {
                    ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32 " block %" PRIu32
                              " duplicate region.enter %" PRIu32, fn->id, b, in->scope_id);
                    return false;
                }
                if (!array_push(mod->arena, &rstk, in->scope_id)) {
                    ir_verify_report(mod->arena, diags, "ir verify: out of memory");
                    return false;
                }
            } else if (in->op == IR_REGION_EXIT) {
                if (!ir_verify_stack_contains(stk.items, stk.len, in->scope_id)) {
                    ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32 " block %" PRIu32
                              " region.exit %" PRIu32 " outside scope %" PRIu32,
                              fn->id, b, in->scope_id, in->scope_id);
                    return false;
                }
                if (rstk.len == 0 || rstk.items[rstk.len - 1] != in->scope_id) {
                    ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32 " block %" PRIu32
                              " unbalanced region.exit %" PRIu32, fn->id, b, in->scope_id);
                    return false;
                }
                rstk.len--;
            } else if (ir_inst_allocates(in) &&
                       ir_inst_alloc_kind(in) == IR_ALLOC_REGION) {
                uint32_t rs = ir_inst_alloc_scope(in);
                if (!ir_verify_stack_contains(rstk.items, rstk.len, rs)) {
                    ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32 " block %" PRIu32
                              " alloc references inactive region %" PRIu32,
                              fn->id, b, rs);
                    return false;
                }
            }
        }
        if (blk->term.kind == IR_TERM_RET) {
            if (rstk.len != 0) {
                ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32 " block %" PRIu32
                          " ret with %" PRIu32 " unclosed region(s)",
                          fn->id, b, (uint32_t)rstk.len);
                return false;
            }
            if (stk.len != 0) {
                ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32 " block %" PRIu32
                          " ret with %" PRIu32 " unclosed scope(s)",
                          fn->id, b, (uint32_t)stk.len);
                return false;
            }
            continue;
        }
        if (blk->term.kind == IR_TERM_UNREACHABLE) {
            if (rstk.len != 0) {
                ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32 " block %" PRIu32
                          " unreachable with %" PRIu32 " unclosed region(s)",
                          fn->id, b, (uint32_t)rstk.len);
                return false;
            }
            continue;
        }
        ir_block_id_t succs[2];
        uint32_t nsucc = 0;
        if (blk->term.kind == IR_TERM_BR) {
            succs[nsucc++] = blk->term.target;
        } else if (blk->term.kind == IR_TERM_COND_BR) {
            succs[nsucc++] = blk->term.target;
            succs[nsucc++] = blk->term.else_bb;
        }
        for (uint32_t s = 0; s < nsucc; s++) {
            ir_block_id_t t = succs[s];
            if (!entry[t].set) {
                entry[t].set = true;
                entry[t].len = (uint32_t)stk.len;
                entry[t].rlen = (uint32_t)rstk.len;
                if (stk.len > 0) {
                    entry[t].items = arena_alloc(mod->arena, stk.len * sizeof(uint32_t));
                    if (entry[t].items == nullptr) {
                        ir_verify_report(mod->arena, diags, "ir verify: out of memory");
                        return false;
                    }
                    memcpy(entry[t].items, stk.items, stk.len * sizeof(uint32_t));
                }
                if (rstk.len > 0) {
                    entry[t].regions = arena_alloc(mod->arena, rstk.len * sizeof(uint32_t));
                    if (entry[t].regions == nullptr) {
                        ir_verify_report(mod->arena, diags, "ir verify: out of memory");
                        return false;
                    }
                    memcpy(entry[t].regions, rstk.items, rstk.len * sizeof(uint32_t));
                }
                queue[tail++] = t;
            } else if (entry[t].len != stk.len ||
                       (stk.len > 0 &&
                        memcmp(entry[t].items, stk.items, stk.len * sizeof(uint32_t)) != 0)) {
                ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32 " block %" PRIu32
                          " scope stack mismatch on edge to block %" PRIu32,
                          fn->id, b, t);
                return false;
            } else if (entry[t].rlen != rstk.len ||
                       (rstk.len > 0 &&
                        memcmp(entry[t].regions, rstk.items,
                               rstk.len * sizeof(uint32_t)) != 0)) {
                ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32 " block %" PRIu32
                          " region stack mismatch on edge to block %" PRIu32,
                          fn->id, b, t);
                return false;
            }
        }
    }
    return true;
}
