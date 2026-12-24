/*
 * llvmgen/emit/fn.c - Function body emission, shape layout initialization,
 * and whole-module `llvmgen_emit`.
 */

#include "llvmgen/internal.h"

#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <llvm-c/Analysis.h>
#include <llvm-c/Target.h>
#include <llvm-c/TargetMachine.h>
#include <llvm-c/Transforms/PassBuilder.h>

#include "base/blake3.h"
#include "llvmgen/inline_list.h"
#include "llvmgen/inline_rc.h"
#include "xo_rt.h"

/* Lets the slots of large parameters and captures be the memory they come in, if
 * the function does not write to them. */
static bool use_given_places(gen_t *g, const ir_fn_t *fn) {
    bool *written = arena_alloc_zeroed(g->arena, fn->slots.len + 1);
    if (written == nullptr) {
        g->oom = true;
        return false;
    }
    for (size_t i = 0; i < fn->insts.len; i++) {
        const ir_inst_t *in = &fn->insts.items[i];
        if (in->op == IR_STORE_SLOT || in->op == IR_RELEASE_SLOT) {
            written[in->slot_op.slot] = true;
        } else if (in->op == IR_FIELD_SET) {
            written[in->field_set.slot] = true;
        }
    }
    LLVMTypeRef env_ty = fn->ncaptures > 0 ? lg_build_env_type(g, fn) : nullptr;
    if (fn->ncaptures > 0 && env_ty == nullptr) {
        return false;
    }
    for (uint32_t c = 0; c < fn->ncaptures; c++) {
        ir_slot_id_t s = fn->captures[c];
        if (!written[s] && !g->slot_is_ptr[s] && lg_passes_address(g, fn->slots.items[s].type)) {
            g->slots[s] =
                LLVMBuildStructGEP2(g->builder, env_ty, LLVMGetParam(g->cur_fn, 0), c, "capp");
        }
    }
    for (uint32_t p = 0; p < fn->nparams; p++) {
        ir_slot_id_t s = fn->params[p];
        if (!written[s] && !g->slot_is_ptr[s] && lg_passes_address(g, fn->slots.items[s].type)) {
            g->slots[s] = LLVMGetParam(g->cur_fn, p + (fn->ncaptures > 0 ? 1 : 0));
        }
    }
    return true;
}

void lg_emit_fn(gen_t *g, const ir_fn_t *fn) {
    g->fn = fn;
    g->cur_fn = g->fn_vals[fn->id];
    g->main_result = nullptr;
    g->main_exit = nullptr;
    g->main_has_return = false;
    g->strbuf_alloca = nullptr;
    g->strlen_alloca = nullptr;

    g->slots = fn->slots.len > 0
                   ? arena_alloc_zeroed(g->arena, fn->slots.len * sizeof *g->slots)
                   : nullptr;
    g->slot_is_ptr = fn->slots.len > 0
                         ? arena_alloc_zeroed(g->arena, fn->slots.len * sizeof *g->slot_is_ptr)
                         : nullptr;
    g->vals = fn->nvalues > 0
                  ? arena_alloc_zeroed(g->arena, (size_t)fn->nvalues * sizeof *g->vals)
                  : nullptr;
    g->places = arena_alloc_zeroed(g->arena, ((size_t)fn->nvalues + 1) * sizeof *g->places);
    g->slot_writes = arena_alloc_zeroed(g->arena, (fn->slots.len + 1) * sizeof *g->slot_writes);
    g->blocks = arena_alloc_zeroed(g->arena, fn->blocks.len * sizeof *g->blocks);
    g->region_ids.len = 0;
    g->region_allocas.len = 0;
    g->join_frame_ids.len = 0;
    g->join_frame_allocas.len = 0;
    if ((fn->slots.len > 0 && (g->slots == nullptr || g->slot_is_ptr == nullptr)) ||
        (fn->nvalues > 0 && g->vals == nullptr) || g->places == nullptr ||
        g->slot_writes == nullptr || g->blocks == nullptr) {
        g->oom = true;
        return;
    }

    /* Check whether fn uses synthetic IR_ALLOC (non-list) pointers or IR_STR_BUILD. */
    bool has_raw_alloc = false;
    bool has_str_build = false;
    for (size_t i = 0; i < fn->insts.len; i++) {
        if (fn->insts.items[i].op == IR_ALLOC && !type_is_list(g->ir->types, fn->insts.items[i].type)) {
            has_raw_alloc = true;
        } else if (fn->insts.items[i].op == IR_STR_BUILD ||
                   fn->insts.items[i].op == IR_STR_REPEAT ||
                   fn->insts.items[i].op == IR_STR_JOIN ||
                   (fn->insts.items[i].op == IR_PRINT &&
                    (fn->insts.items[i].flags & IR_F_STDERR) != 0)) {
            has_str_build = true;
        }
    }
    if (has_raw_alloc && fn->slots.len > 0 && fn->nvalues > 0) {
        bool *val_is_ptr = arena_alloc_zeroed(g->arena, (size_t)fn->nvalues * sizeof *val_is_ptr);
        if (val_is_ptr == nullptr) {
            g->oom = true;
            return;
        }
        bool changed = true;
        while (changed) {
            changed = false;
            for (size_t i = 0; i < fn->insts.len; i++) {
                const ir_inst_t *in = &fn->insts.items[i];
                if (in->op == IR_ALLOC && !type_is_list(g->ir->types, in->type) &&
                    in->result < fn->nvalues && !val_is_ptr[in->result]) {
                    val_is_ptr[in->result] = true;
                    changed = true;
                } else if (in->op == IR_STORE_SLOT && in->slot_op.val < fn->nvalues &&
                           in->slot_op.slot < fn->slots.len && val_is_ptr[in->slot_op.val] &&
                           !g->slot_is_ptr[in->slot_op.slot]) {
                    g->slot_is_ptr[in->slot_op.slot] = true;
                    changed = true;
                } else if (in->op == IR_LOAD_SLOT && in->result < fn->nvalues &&
                           in->slot_op.slot < fn->slots.len && g->slot_is_ptr[in->slot_op.slot] &&
                           !val_is_ptr[in->result]) {
                    val_is_ptr[in->result] = true;
                    changed = true;
                }
            }
        }
    }

    for (size_t b = 0; b < fn->blocks.len; b++) {
        const char *label = fn->blocks.items[b].label;
        g->blocks[b] = LLVMAppendBasicBlockInContext(g->ctx, g->cur_fn,
                                                     label != nullptr ? label : "bb");
    }
    LLVMPositionBuilderAtEnd(g->builder, g->blocks[0]);

    if (!use_given_places(g, fn)) {
        return;
    }
    for (size_t s = 0; s < fn->slots.len; s++) {
        type_id_t st = fn->slots.items[s].type;
        if (g->slots[s] != nullptr) {
            continue;
        }
        if (st == TYPE_NONE || st == TYPE_UNIT || type_is_sentinel(st)) {
            continue;
        }
        LLVMTypeRef alloca_ty = g->slot_is_ptr[s] ? LLVMPointerTypeInContext(g->ctx, 0)
                                                  : lg_llvm_type_of(g, st);
        if (alloca_ty == nullptr) {
            return;
        }
        char slot_name[32];
        snprintf(slot_name, sizeof slot_name, "slot.%zu", s);
        g->slots[s] = LLVMBuildAlloca(g->builder, alloca_ty, slot_name);
    }

    /* Zero-initialize each slot targeted by IR_RELEASE_SLOT once so first store is safe. */
    bool *zeroed = nullptr;
    if (fn->slots.len > 0) {
        zeroed = arena_alloc_zeroed(g->arena, fn->slots.len * sizeof *zeroed);
        if (zeroed == nullptr) {
            g->oom = true;
            return;
        }
    }
    for (size_t i = 0; i < fn->insts.len; i++) {
        if (fn->insts.items[i].op == IR_RELEASE_SLOT) {
            ir_slot_id_t s = fn->insts.items[i].slot_op.slot;
            if (s < fn->slots.len && g->slots[s] != nullptr && !zeroed[s]) {
                zeroed[s] = true;
                LLVMTypeRef sty = lg_llvm_type_of(g, fn->slots.items[s].type);
                if (sty != nullptr) {
                    LLVMBuildStore(g->builder, LLVMConstNull(sty), g->slots[s]);
                }
            }
        }
    }

    for (size_t i = 0; i < fn->insts.len; i++) {
        const ir_inst_t *in = &fn->insts.items[i];
        if (in->op == IR_REGION_ENTER && lg_find_region_alloca(g, in->scope_id) == nullptr) {
            LLVMTypeRef reg_ty = LLVMArrayType2(LLVMInt8TypeInContext(g->ctx), XO_REGION_ABI_SIZE);
            char rname[32];
            snprintf(rname, sizeof rname, "region.%" PRIu32, in->scope_id);
            LLVMValueRef ra = LLVMBuildAlloca(g->builder, reg_ty, rname);
            LLVMSetAlignment(ra, (unsigned)alignof(max_align_t));
            if (!array_push(g->arena, &g->region_ids, in->scope_id) ||
                !array_push(g->arena, &g->region_allocas, ra)) {
                g->oom = true;
                return;
            }
        } else if (in->op == IR_JOIN_FRAME_ENTER &&
                   lg_find_join_frame_alloca(g, in->scope_id) == nullptr) {
            LLVMTypeRef jf_ty =
                LLVMArrayType2(LLVMInt8TypeInContext(g->ctx), XO_JOIN_FRAME_ABI_SIZE);
            char jname[32];
            snprintf(jname, sizeof jname, "jframe.%" PRIu32, in->scope_id);
            LLVMValueRef ja = LLVMBuildAlloca(g->builder, jf_ty, jname);
            LLVMSetAlignment(ja, (unsigned)alignof(max_align_t));
            if (!array_push(g->arena, &g->join_frame_ids, in->scope_id) ||
                !array_push(g->arena, &g->join_frame_allocas, ja)) {
                g->oom = true;
                return;
            }
        }
    }

    if (has_str_build) {
        g->strbuf_alloca = LLVMBuildAlloca(g->builder, lg_llvm_strbuf_type(g->ctx), "strbuf");
        g->strlen_alloca = LLVMBuildAlloca(g->builder, LLVMInt64TypeInContext(g->ctx), "strlen");
    }

    bool is_main = !g->per_fn_mode && fn->id == 0;
    if (is_main && fn->return_type != TYPE_UNIT) {
        LLVMTypeRef res_ty = lg_llvm_type_of(g, fn->return_type);
        if (res_ty == nullptr) {
            return;
        }
        g->main_result = LLVMBuildAlloca(g->builder, res_ty, "main.result");
        g->main_exit = LLVMAppendBasicBlockInContext(g->ctx, g->cur_fn, "main.exit");
    }

    unsigned param_base = 0;
    if (fn->ncaptures > 0) {
        LLVMValueRef env_ptr = LLVMGetParam(g->cur_fn, 0);
        LLVMTypeRef env_ty = lg_build_env_type(g, fn);
        if (env_ty == nullptr) {
            return;
        }
        for (uint32_t c = 0; c < fn->ncaptures; c++) {
            ir_slot_id_t sl = fn->captures[c];
            if (g->slots[sl] == nullptr || LLVMIsAAllocaInst(g->slots[sl]) == nullptr) {
                continue;
            }
            LLVMTypeRef cty = lg_llvm_type_of(g, fn->slots.items[sl].type);
            LLVMValueRef cp = LLVMBuildStructGEP2(g->builder, env_ty, env_ptr, c, "capp");
            LLVMValueRef cv = LLVMBuildLoad2(g->builder, cty, cp, "capv");
            LLVMBuildStore(g->builder, cv, g->slots[sl]);
        }
        param_base = 1;
    }
    for (uint32_t p = 0; p < fn->nparams; p++) {
        ir_slot_id_t sl = fn->params[p];
        if (g->slots[sl] != nullptr && LLVMIsAAllocaInst(g->slots[sl]) != nullptr) {
            LLVMValueRef given = LLVMGetParam(g->cur_fn, param_base + p);
            type_id_t type = fn->slots.items[sl].type;
            if (lg_passes_address(g, type)) {
                given = LLVMBuildLoad2(g->builder, lg_llvm_type_of(g, type), given, "given");
            }
            LLVMBuildStore(g->builder, given, g->slots[sl]);
        }
    }

    for (size_t b = 0; b < fn->blocks.len && !g->oom && g->error == nullptr; b++) {
        const ir_block_t *blk = &fn->blocks.items[b];
        if (b > 0) {
            LLVMPositionBuilderAtEnd(g->builder, g->blocks[b]);
        }
        for (uint32_t i = 0; i < blk->inst_count && !g->oom && g->error == nullptr; i++) {
            lg_emit_ir_inst(g, &fn->insts.items[blk->first_inst + i]);
        }
        if (g->oom || g->error != nullptr) {
            return;
        }
        switch (blk->term.kind) {
        case IR_TERM_BR:
            LLVMBuildBr(g->builder, g->blocks[blk->term.target]);
            break;
        case IR_TERM_COND_BR:
            LLVMBuildCondBr(g->builder, g->vals[blk->term.cond],
                            g->blocks[blk->term.target], g->blocks[blk->term.else_bb]);
            break;
        case IR_TERM_RET:
            if (blk->term.err_exit) {
                LLVMTypeRef set_ty = nullptr;
                LLVMValueRef set_fn = lg_get_rt_helper(g->mod, g->ctx, "xo_set_err_exit",
                                                       nullptr, 0, &set_ty);
                LLVMBuildCall2(g->builder, set_ty, set_fn, nullptr, 0, "");
                if (fn->return_type == TYPE_UNIT) {
                    LLVMBuildRetVoid(g->builder);
                } else {
                    LLVMTypeRef rt = lg_llvm_type_of(g, fn->return_type);
                    LLVMBuildRet(g->builder, LLVMConstNull(rt));
                }
            } else if (fn->return_type == TYPE_UNIT || blk->term.ret_val == IR_VAL_NONE) {
                LLVMBuildRetVoid(g->builder);
            } else if (is_main && g->main_result != nullptr) {
                LLVMBuildStore(g->builder, g->vals[blk->term.ret_val], g->main_result);
                LLVMBuildBr(g->builder, g->main_exit);
                g->main_has_return = true;
            } else {
                LLVMBuildRet(g->builder, g->vals[blk->term.ret_val]);
            }
            break;
        case IR_TERM_UNREACHABLE:
            LLVMBuildUnreachable(g->builder);
            break;
        default:
            lg_fail(g, "block %zu in fn %" PRIu32 " has no terminator", b, fn->id);
            return;
        }
    }

    if (g->main_exit != nullptr) {
        if (g->main_has_return) {
            LLVMPositionBuilderAtEnd(g->builder, g->main_exit);
            LLVMTypeRef res_ty = lg_llvm_type_of(g, fn->return_type);
            if (res_ty != nullptr) {
                LLVMValueRef val = LLVMBuildLoad2(g->builder, res_ty, g->main_result, "result");
                LLVMBuildRet(g->builder, val);
            }
        } else {
            LLVMDeleteBasicBlock(g->main_exit);
        }
    }
}

static bool ensure_shape_body(gen_t *g, size_t s, uint8_t *done);

static bool ensure_type_ready(gen_t *g, type_id_t ty, uint8_t *done) {
    if (type_is_shape(g->ir->types, ty)) {
        return ensure_shape_body(g, type_shape_id(g->ir->types, ty), done);
    }
    if (type_is_sum(g->ir->types, ty)) {
        uint32_t nv = type_sum_variant_count(g->ir->types, ty);
        for (uint32_t v = 0; v < nv; v++) {
            if (!ensure_type_ready(g, type_sum_variant_type(g->ir->types, ty, v), done)) {
                return false;
            }
        }
    }
    return true;
}

static bool ensure_shape_body(gen_t *g, size_t s, uint8_t *done) {
    if (done[s] == 2) {
        return true;
    }
    if (done[s] == 1) {
        return true;
    }
    done[s] = 1;
    const shape_info_t *shape = &g->ir->shapes->items[s];
    for (uint32_t f = 0; f < shape->nfields; f++) {
        if (!ensure_type_ready(g, ir_field_type(g->ir, (shape_id_t)s, f), done)) {
            return false;
        }
    }
    LLVMTypeRef *ftys = nullptr;
    if (shape->nfields > 0) {
        ftys = arena_alloc(g->arena, (size_t)shape->nfields * sizeof *ftys);
        if (ftys == nullptr) {
            g->oom = true;
            return false;
        }
        for (uint32_t f = 0; f < shape->nfields; f++) {
            ftys[f] = lg_llvm_type_of(g, ir_field_type(g->ir, (shape_id_t)s, f));
            if (ftys[f] == nullptr) {
                return false;
            }
        }
    }
    LLVMStructSetBody(g->shape_types[s], ftys, shape->nfields, /*Packed=*/0);
    done[s] = 2;
    return true;
}

bool lg_init_shapes(gen_t *g) {
    size_t nshapes = g->ir->shapes != nullptr ? g->ir->shapes->len : 0;
    for (size_t s = 0; s < nshapes && !g->oom && g->error == nullptr; s++) {
        char sname[32];
        snprintf(sname, sizeof sname, "xo.shape.%zu", s);
        g->shape_types[s] = LLVMStructCreateNamed(g->ctx, sname);
    }
    if (nshapes > 0) {
        uint8_t *done = arena_alloc_zeroed(g->arena, nshapes);
        if (done == nullptr) {
            g->oom = true;
            return false;
        }
        for (size_t s = 0; s < nshapes && !g->oom && g->error == nullptr; s++) {
            if (!ensure_shape_body(g, s, done)) {
                return false;
            }
        }
    }
    if (nshapes > 0 && !g->oom && g->error == nullptr) {
        g->nshape_descs = (uint32_t)nshapes;
        g->shape_descs = arena_alloc_zeroed(g->arena, nshapes * sizeof *g->shape_descs);
        if (g->shape_descs == nullptr) {
            g->oom = true;
            return false;
        }
        for (size_t s = 0; s < nshapes && !g->oom && g->error == nullptr; s++) {
            const shape_info_t *shape = &g->ir->shapes->items[s];
            g->shape_descs[s].name = shape->name;
            g->shape_descs[s].nfields = shape->nfields;
            if (shape->nfields > 0) {
                g->shape_descs[s].fields =
                    arena_alloc_zeroed(g->arena, shape->nfields * sizeof *g->shape_descs[s].fields);
                if (g->shape_descs[s].fields == nullptr) {
                    g->oom = true;
                    return false;
                }
                for (size_t m = 0; m < shape->members.len; m++) {
                    const shape_member_t *mem = &shape->members.items[m];
                    if (mem->kind != MEMBER_FIELD) {
                        continue;
                    }
                    type_id_t ft = ir_field_type(g->ir, (shape_id_t)s, mem->field_index);
                    g->shape_descs[s].fields[mem->field_index] = (llvmgen_shape_field_t){
                        .name = mem->name,
                        .type = ft,
                        .child_shape = type_shape_id(g->ir->types, ft),
                    };
                }
            }
        }
    }
    return !g->oom && g->error == nullptr;
}

llvmgen_result_t llvmgen_emit(arena_t *arena, const ir_module_t *ir, const char *module_name) {
    llvmgen_result_t res = {0};
    if (arena == nullptr || ir == nullptr || ir->oom || !ir->ok || ir->fns.len == 0) {
        res.error = lg_fmt_error(arena, "cannot generate LLVM IR from an unverified or invalid IR module");
        if (res.error == nullptr) {
            res.oom = true;
        }
        return res;
    }

    size_t ninst = ir->fns.len;
    LLVMContextRef ctx = LLVMContextCreate();
    if (ctx == nullptr) {
        res.oom = true;
        return res;
    }
    LLVMModuleRef mod = LLVMModuleCreateWithNameInContext(module_name != nullptr ? module_name : "xo",
                                                          ctx);
    LLVMBuilderRef builder = LLVMCreateBuilderInContext(ctx);
    if (mod == nullptr || builder == nullptr) {
        if (builder != nullptr) LLVMDisposeBuilder(builder);
        if (mod != nullptr) LLVMDisposeModule(mod);
        LLVMContextDispose(ctx);
        res.oom = true;
        return res;
    }

    size_t nshapes = ir->shapes != nullptr ? ir->shapes->len : 0;
    size_t nstrs = ir->strings.len;
    gen_t g = {
        .arena = arena,
        .ir = ir,
        .ctx = ctx,
        .mod = mod,
        .builder = builder,
        .fn_vals = arena_alloc_zeroed(arena, ninst * sizeof *g.fn_vals),
        .fn_types = arena_alloc_zeroed(arena, ninst * sizeof *g.fn_types),
        .shape_types = nshapes > 0 ? arena_alloc_zeroed(arena, nshapes * sizeof *g.shape_types)
                                   : nullptr,
        .str_vals = nstrs > 0 ? arena_alloc_zeroed(arena, nstrs * sizeof *g.str_vals) : nullptr,
    };
    if (g.fn_vals == nullptr || g.fn_types == nullptr ||
        (nshapes > 0 && g.shape_types == nullptr) || (nstrs > 0 && g.str_vals == nullptr)) {
        g.oom = true;
    }

    if (!g.oom && g.error == nullptr) {
        (void)lg_init_shapes(&g);
    }

    for (size_t i = 0; i < ninst && !g.oom && g.error == nullptr; i++) {
        (void)lg_declare_fn(&g, &ir->fns.items[i]);
    }
    for (size_t i = 0; i < ninst && !g.oom && g.error == nullptr; i++) {
        lg_emit_fn(&g, &ir->fns.items[i]);
    }

    LLVMDisposeBuilder(builder);
    if (g.alloc_dl != nullptr) LLVMDisposeTargetData(g.alloc_dl);
    if (g.alloc_tm != nullptr) LLVMDisposeTargetMachine(g.alloc_tm);

    if (g.oom || g.error != nullptr) {
        LLVMDisposeModule(mod);
        LLVMContextDispose(ctx);
        res.oom = g.oom;
        res.error = g.error;
        return res;
    }

    char *verify_msg = nullptr;
    if (LLVMVerifyModule(mod, LLVMReturnStatusAction, &verify_msg) != 0) {
        res.error = lg_fmt_error(arena, "LLVM module verification failed: %s",
                              verify_msg != nullptr ? verify_msg : "unknown error");
        if (verify_msg != nullptr) LLVMDisposeMessage(verify_msg);
        LLVMDisposeModule(mod);
        LLVMContextDispose(ctx);
        if (res.error == nullptr) res.oom = true;
        return res;
    }
    if (verify_msg != nullptr) LLVMDisposeMessage(verify_msg);

    res.ctx = ctx;
    res.mod = mod;
    res.main_return_type = ir->fns.items[0].return_type;
    res.main_shape_id = type_is_shape(ir->types, res.main_return_type)
                            ? type_shape_id(ir->types, res.main_return_type)
                            : UINT32_MAX;
    res.main_is_list = type_is_list(ir->types, res.main_return_type);
    res.types = ir->types;
    res.shapes_ir = ir->shapes;
    res.shape_field_types = ir->shape_field_types;
    res.cap_fn_nodes = ir->cap_fn_nodes;
    res.n_cap_fn_nodes = ir->n_cap_fn_nodes;
    res.shapes = g.shape_descs;
    res.nshapes = g.nshape_descs;
    res.ok = true;
    return res;
}

