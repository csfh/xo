/*
 * llvmgen/emit/inst.c - Per-instruction LLVM IR lowering (constants,
 * allocations, lists, strings, RC, slots, shapes, calls, control markers).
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

/* ---- Function declaration & IR instruction emission ---- */

void llvmgen_fn_symbol(const uint8_t hash[XO_BLAKE3_OUT_LEN], char buf[70]) {
    memcpy(buf, "xo.h.", 5);
    xo_blake3_hex(hash, buf + 5);
}

static uint32_t count_parts(LLVMTypeRef ty) {
    if (LLVMGetTypeKind(ty) != LLVMStructTypeKind) {
        return 1;
    }
    uint32_t n = 0;
    for (unsigned i = 0; i < LLVMCountStructElementTypes(ty); i++) {
        n += count_parts(LLVMStructGetTypeAtIndex(ty, i));
    }
    return n;
}

bool lg_passes_address(gen_t *g, type_id_t type) {
    static constexpr uint32_t MAX_PARTS = 8;
    if (!type_is_shape(g->ir->types, type) && !type_is_tuple(g->ir->types, type)) {
        return false;
    }
    LLVMTypeRef ty = lg_llvm_type_of(g, type);
    return ty != nullptr && count_parts(ty) > MAX_PARTS;
}

/* Where a value still is in memory, or NULL. */
static LLVMValueRef place_of(const gen_t *g, ir_val_t v) {
    const lg_place_t *p = &g->places[v];
    return p->addr != nullptr && g->slot_writes[p->slot] == p->writes ? p->addr : nullptr;
}

/* A part of a large value, read alone if the value is still in memory. */
static LLVMValueRef emit_part(gen_t *g, const ir_inst_t *in, LLVMTypeRef base_ty,
                              const char *name) {
    LLVMValueRef at = place_of(g, in->field_get.base);
    uint32_t index = in->field_get.field_index;
    if (at == nullptr) {
        return LLVMBuildExtractValue(g->builder, g->vals[in->field_get.base], index, name);
    }
    LLVMValueRef part = LLVMBuildStructGEP2(g->builder, base_ty, at, index, "partp");
    g->places[in->result] = g->places[in->field_get.base];
    g->places[in->result].addr = part;
    return LLVMBuildLoad2(g->builder, lg_llvm_type_of(g, in->type), part, name);
}

static void add_param_attr(gen_t *g, LLVMValueRef fn, unsigned param, const char *name) {
    unsigned kind = LLVMGetEnumAttributeKindForName(name, strlen(name));
    LLVMAddAttributeAtIndex(fn, param + 1, LLVMCreateEnumAttribute(g->ctx, kind, 0));
}

LLVMTypeRef lg_build_fn_type(gen_t *g, const ir_fn_t *fn) {
    LLVMTypeRef ret_ty = lg_llvm_type_of(g, fn->return_type);
    if (ret_ty == nullptr) {
        return nullptr;
    }
    unsigned base = fn->ncaptures > 0 ? 1u : 0u;
    unsigned total = base + fn->nparams;
    LLVMTypeRef *param_tys = nullptr;
    if (total > 0) {
        param_tys = arena_alloc(g->arena, (size_t)total * sizeof *param_tys);
        if (param_tys == nullptr) {
            g->oom = true;
            return nullptr;
        }
        if (base > 0) {
            param_tys[0] = LLVMPointerTypeInContext(g->ctx, 0);
        }
        for (uint32_t i = 0; i < fn->nparams; i++) {
            type_id_t pt = fn->slots.items[fn->params[i]].type;
            param_tys[base + i] = lg_passes_address(g, pt) ? LLVMPointerTypeInContext(g->ctx, 0)
                                                           : lg_llvm_type_of(g, pt);
            if (param_tys[base + i] == nullptr) {
                return nullptr;
            }
        }
    }
    return LLVMFunctionType(ret_ty, param_tys, total, /*IsVarArg=*/0);
}

bool lg_declare_fn(gen_t *g, const ir_fn_t *fn) {
    if (g->fn_vals[fn->id] != nullptr) {
        return true;
    }
    LLVMTypeRef fn_ty = lg_build_fn_type(g, fn);
    if (fn_ty == nullptr) {
        return false;
    }
    char name[70];
    if (g->per_fn_mode) {
        llvmgen_fn_symbol(g->fn_hashes[fn->id], name);
    } else {
        snprintf(name, sizeof name, "xo.%" PRIu32, fn->id);
    }
    /* Reuse existing declaration if two fn_ids share the exact same content hash. */
    LLVMValueRef llvm_fn = LLVMGetNamedFunction(g->mod, name);
    if (llvm_fn == nullptr) {
        llvm_fn = LLVMAddFunction(g->mod, name, fn_ty);
        LLVMSetLinkage(llvm_fn, LLVMExternalLinkage);
        for (uint32_t i = 0; i < fn->nparams; i++) {
            if (lg_passes_address(g, fn->slots.items[fn->params[i]].type)) {
                unsigned param = i + (fn->ncaptures > 0 ? 1 : 0);
                add_param_attr(g, llvm_fn, param, "noalias");
                add_param_attr(g, llvm_fn, param, "readonly");
                add_param_attr(g, llvm_fn, param, "captures"); /* 0: none of it */
            }
        }
    }
    g->fn_types[fn->id] = fn_ty;
    g->fn_vals[fn->id] = llvm_fn;
    return true;
}

/* Zero/sign-extends an integer index to `i64` for unsigned bounds comparison. */
LLVMValueRef lg_idx_to_i64(gen_t *g, LLVMValueRef idx, type_id_t idx_ty) {
    unsigned bits = lg_type_bits(idx_ty);
    if (bits == 64) {
        return idx;
    }
    LLVMTypeRef i64_ty = LLVMInt64TypeInContext(g->ctx);
    return type_is_signed_int(idx_ty) ? LLVMBuildSExt(g->builder, idx, i64_ty, "isext")
                                      : LLVMBuildZExt(g->builder, idx, i64_ty, "izext");
}

void lg_emit_ir_inst(gen_t *g, const ir_inst_t *in) {
    const ir_fn_t *fn = g->fn;
    LLVMValueRef out = nullptr;

    switch (in->op) {
    case IR_CONST_INT: {
        LLVMTypeRef ty = lg_llvm_type_of(g, in->type);
        if (ty == nullptr) {
            return;
        }
        unsigned bits = lg_type_bits(in->type);
        uint64_t masked = bits < 64 ? (in->ival & ((UINT64_C(1) << bits) - 1)) : in->ival;
        out = LLVMConstInt(ty, masked, /*SignExtend=*/0);
        break;
    }
    case IR_CONST_FLOAT: {
        LLVMTypeRef ty = lg_llvm_type_of(g, in->type);
        if (ty == nullptr) {
            return;
        }
        out = LLVMConstReal(ty, in->fval);
        break;
    }
    case IR_CONST_BOOL:
        out = LLVMConstInt(LLVMInt1TypeInContext(g->ctx), in->bval ? 1 : 0, 0);
        break;
    case IR_CONST_STR:
        out = lg_get_str_const(g, in->str_id);
        break;
    case IR_CONST_UNIT:
        out = LLVMGetUndef(LLVMInt1TypeInContext(g->ctx));
        break;
    case IR_MAP_NEW:
    case IR_MAP_LEN:
    case IR_MAP_SEED:
    case IR_MAP_HASH_KEY:
    case IR_MAP_BUCKET_INDEX:
    case IR_MAP_HAS:
    case IR_MAP_PUT:
    case IR_MAP_GET:
    case IR_MAP_REMOVE:
    case IR_MAP_KEYS:
    case IR_MAP_VALUES:
    case IR_MAP_ENTRIES:
        (void)lg_emit_map_inst(g, in, &out);
        break;
    case IR_CONST_FN: {
        LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(g->ctx, 0);
        if (type_is_closure(g->ir->types, in->type) &&
            in->fn_ref.target != INSTANCE_NONE && in->fn_ref.target < g->ir->fns.len) {
            LLVMTypeRef cl_ty = lg_llvm_closure_type(g->ctx);
            LLVMValueRef thunk = lg_get_closure_thunk(g, in->fn_ref.target, in->type);
            if (thunk == nullptr) {
                return;
            }
            LLVMValueRef agg = LLVMGetUndef(cl_ty);
            agg = LLVMBuildInsertValue(g->builder, agg, thunk, 0, "cfn");
            agg = LLVMBuildInsertValue(g->builder, agg, LLVMConstNull(ptr_ty), 1, "cenv");
            out = agg;
        } else {
            LLVMTypeRef fty = lg_llvm_type_of(g, in->type);
            out = fty != nullptr ? LLVMConstNull(fty) : LLVMConstNull(ptr_ty);
        }
        break;
    }
    case IR_CLOSURE_NEW: {
        uint32_t target_id = in->closure_new.target;
        if (target_id >= g->ir->fns.len) {
            lg_fail(g, "invalid closure.new target %" PRIu32, target_id);
            return;
        }
        const ir_fn_t *target = &g->ir->fns.items[target_id];
        LLVMTypeRef env_ty = lg_build_env_type(g, target);
        LLVMTargetDataRef dl = lg_get_alloc_datalayout(g);
        if (env_ty == nullptr || dl == nullptr) {
            return;
        }
        uint64_t size = LLVMABISizeOfType(dl, env_ty);
        if (size == 0) {
            size = 1;
        }
        uint64_t align = LLVMABIAlignmentOfType(dl, env_ty);
        if (align == 0) {
            align = 1;
        }
        LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(g->ctx, 0);
        LLVMTypeRef i64_ty = LLVMInt64TypeInContext(g->ctx);
        LLVMValueRef env_ptr = nullptr;
        if (in->closure_new.kind == IR_ALLOC_REGION) {
            LLVMValueRef reg = lg_find_region_alloca(g, in->closure_new.scope_id);
            if (reg == nullptr) {
                lg_fail(g, "closure.new missing region %" PRIu32, in->closure_new.scope_id);
                return;
            }
            LLVMTypeRef rparams[3] = {ptr_ty, i64_ty, i64_ty};
            LLVMTypeRef rfn_ty = nullptr;
            LLVMValueRef rfn = lg_get_rt_fn(g->mod, g->ctx, "xo_region_alloc", ptr_ty,
                                            rparams, 3, &rfn_ty);
            LLVMValueRef rargs[3] = {reg, LLVMConstInt(i64_ty, size, 0),
                                     LLVMConstInt(i64_ty, align, 0)};
            env_ptr = LLVMBuildCall2(g->builder, rfn_ty, rfn, rargs, 3, "cenvr");
        } else {
            LLVMValueRef drop_fn = lg_get_env_drop_fn(g, target_id);
            if (drop_fn == nullptr) {
                return;
            }
            LLVMTypeRef rparams[3] = {i64_ty, i64_ty, ptr_ty};
            LLVMTypeRef rfn_ty = nullptr;
            LLVMValueRef rfn = lg_get_rt_fn(g->mod, g->ctx, "xo_rc_alloc", ptr_ty,
                                            rparams, 3, &rfn_ty);
            LLVMValueRef rargs[3] = {LLVMConstInt(i64_ty, size, 0),
                                     LLVMConstInt(i64_ty, align, 0),
                                     drop_fn};
            env_ptr = LLVMBuildCall2(g->builder, rfn_ty, rfn, rargs, 3, "cenvrc");
        }
        for (uint32_t c = 0; c < in->closure_new.arg_count; c++) {
            ir_val_t cv = fn->args.items[in->closure_new.arg_start + c];
            LLVMValueRef fp = LLVMBuildStructGEP2(g->builder, env_ty, env_ptr, c, "ecsp");
            LLVMBuildStore(g->builder, g->vals[cv], fp);
        }
        LLVMValueRef thunk = lg_get_closure_thunk(g, target_id, in->type);
        if (thunk == nullptr) {
            return;
        }
        LLVMTypeRef cl_ty = lg_llvm_closure_type(g->ctx);
        LLVMValueRef agg = LLVMGetUndef(cl_ty);
        agg = LLVMBuildInsertValue(g->builder, agg, thunk, 0, "clfn");
        agg = LLVMBuildInsertValue(g->builder, agg, env_ptr, 1, "clenv");
        out = agg;
        break;
    }
    case IR_ALLOC:
    case IR_LIST_NEW:
    case IR_LIST_LEN:
    case IR_LIST_GET:
    case IR_LIST_SET:
    case IR_LIST_RESERVE:
    case IR_LIST_PUSH:
    case IR_STR_BUILD:
    case IR_STR_LEN:
    case IR_STR_GET:
    case IR_STR_SLICE:
    case IR_STR_CASE:
    case IR_STR_REPEAT:
    case IR_STR_JOIN:
    case IR_STR_PARSE_INT:
    case IR_STR_PARSE_FLOAT:
    case IR_RTCALL:
        (void)lg_emit_heap_inst(g, fn, in, &out);
        break;
    case IR_RETAIN:
        lg_emit_rc_op_raw(g->ctx, g->mod, g->builder, g->ir->types, g->ir->shapes,
                          g->ir->shape_field_types, g->ir->cap_fn_nodes, g->ir->n_cap_fn_nodes,
                          in->aux_type, g->vals[in->unop.operand], true);
        return;
    case IR_RELEASE:
        lg_emit_rc_op_raw(g->ctx, g->mod, g->builder, g->ir->types, g->ir->shapes,
                          g->ir->shape_field_types, g->ir->cap_fn_nodes, g->ir->n_cap_fn_nodes,
                          in->aux_type, g->vals[in->unop.operand], false);
        return;
    case IR_RELEASE_SLOT: {
        LLVMValueRef slot_ptr = g->slots[in->slot_op.slot];
        g->slot_writes[in->slot_op.slot]++;
        if (slot_ptr != nullptr) {
            LLVMTypeRef sty = lg_llvm_type_of(g, in->aux_type);
            if ((in->flags & IR_F_MOVED) == 0) {
                LLVMValueRef old = LLVMBuildLoad2(g->builder, sty, slot_ptr, "old");
                lg_emit_rc_op_raw(g->ctx, g->mod, g->builder, g->ir->types, g->ir->shapes,
                                  g->ir->shape_field_types, g->ir->cap_fn_nodes, g->ir->n_cap_fn_nodes,
                                  in->aux_type, old, false);
            }
            LLVMBuildStore(g->builder, LLVMConstNull(sty), slot_ptr);
        }
        return;
    }
    case IR_PTR_LOAD: {
        LLVMTypeRef load_ty = lg_llvm_type_of(g, in->type);
        if (load_ty == nullptr) {
            return;
        }
        out = LLVMBuildLoad2(g->builder, load_ty, g->vals[in->unop.operand], "hload");
        break;
    }
    case IR_PTR_STORE:
        LLVMBuildStore(g->builder, g->vals[in->binop.rhs], g->vals[in->binop.lhs]);
        return;
    case IR_LOAD_SLOT: {
        LLVMTypeRef load_ty = (g->slot_is_ptr != nullptr && g->slot_is_ptr[in->slot_op.slot])
                                  ? LLVMPointerTypeInContext(g->ctx, 0)
                                  : lg_llvm_type_of(g, in->type);
        if (load_ty == nullptr) {
            return;
        }
        bool is_recv = fn->slots.items[in->slot_op.slot].is_receiver;
        out = LLVMBuildLoad2(g->builder, load_ty, g->slots[in->slot_op.slot],
                             is_recv ? "self" : "load");
        if (lg_passes_address(g, in->type) && !g->slot_is_ptr[in->slot_op.slot]) {
            g->places[in->result] = (lg_place_t){
                .addr = g->slots[in->slot_op.slot],
                .slot = in->slot_op.slot,
                .writes = g->slot_writes[in->slot_op.slot],
            };
        }
        break;
    }
    case IR_STORE_SLOT: {
        LLVMValueRef ptr = g->slots[in->slot_op.slot];
        g->slot_writes[in->slot_op.slot]++;
        if (ptr != nullptr) {
            LLVMBuildStore(g->builder, g->vals[in->slot_op.val], ptr);
        }
        return;
    }
    case IR_TUPLE_INIT: {
        LLVMTypeRef tup_ty = lg_llvm_type_of(g, in->type);
        LLVMValueRef agg = LLVMGetUndef(tup_ty);
        for (uint32_t f = 0; f < in->struct_init.arg_count; f++) {
            ir_val_t fv = fn->args.items[in->struct_init.arg_start + f];
            agg = LLVMBuildInsertValue(g->builder, agg, g->vals[fv], f, "tins");
        }
        out = agg;
        break;
    }
    case IR_TUPLE_GET:
        out = emit_part(g, in, lg_llvm_type_of(g, in->aux_type), "tfld");
        break;
    case IR_STRUCT_INIT: {
        LLVMTypeRef st_ty = g->shape_types[in->struct_init.shape];
        LLVMValueRef agg = LLVMGetUndef(st_ty);
        for (uint32_t f = 0; f < in->struct_init.arg_count; f++) {
            ir_val_t fv = fn->args.items[in->struct_init.arg_start + f];
            agg = LLVMBuildInsertValue(g->builder, agg, g->vals[fv], f, "ins");
        }
        out = agg;
        break;
    }
    case IR_FIELD_GET: {
        bool is_recv = fn->is_method && in->field_get.shape == fn->shape;
        out = emit_part(g, in, g->shape_types[in->field_get.shape], is_recv ? "rfld" : "fld");
        break;
    }
    case IR_FIELD_SET: {
        LLVMValueRef ptr = g->slots[in->field_set.slot];
        g->slot_writes[in->field_set.slot]++;
        type_id_t cur_ty = fn->slots.items[in->field_set.slot].type;
        for (uint32_t p = 0; p < in->field_set.path_len; p++) {
            shape_id_t sid = type_shape_id(g->ir->types, cur_ty);
            uint32_t fi = fn->field_paths.items[in->field_set.path_start + p];
            ptr = LLVMBuildStructGEP2(g->builder, g->shape_types[sid], ptr, fi, "fgep");
            cur_ty = ir_field_type(g->ir, sid, fi);
        }
        if (ir_type_is_rc_capable(g->ir, cur_ty)) {
            LLVMTypeRef fty = lg_llvm_type_of(g, cur_ty);
            LLVMValueRef old = LLVMBuildLoad2(g->builder, fty, ptr, "oldf");
            lg_emit_rc_op_raw(g->ctx, g->mod, g->builder, g->ir->types, g->ir->shapes,
                              g->ir->shape_field_types, g->ir->cap_fn_nodes, g->ir->n_cap_fn_nodes,
                              cur_ty, old, false);
        }
        LLVMBuildStore(g->builder, g->vals[in->field_set.val], ptr);
        return;
    }
    case IR_BINOP:
        out = lg_emit_binary_op(g, in->tok_op, g->vals[in->binop.lhs], g->vals[in->binop.rhs],
                             in->aux_type);
        break;
    case IR_UNOP:
        out = lg_emit_unary_op(g, in->tok_op, g->vals[in->unop.operand], in->type);
        break;
    case IR_CAST:
        out = lg_emit_cast(g, g->vals[in->unop.operand], in->aux_type, in->type);
        break;
    case IR_CALL: {
        if (in->call.target >= g->ir->fns.len) {
            lg_fail(g, "invalid call target %" PRIu32, in->call.target);
            return;
        }
        const ir_fn_t *callee = &g->ir->fns.items[in->call.target];
        unsigned env_argc = callee->ncaptures > 0 ? 1u : 0u;
        unsigned total_argc = env_argc + in->call.arg_count;
        LLVMValueRef *args = nullptr;
        if (total_argc > 0) {
            args = arena_alloc(g->arena, (size_t)total_argc * sizeof *args);
            if (args == nullptr) {
                g->oom = true;
                return;
            }
            if (env_argc > 0) {
                args[0] = LLVMBuildExtractValue(g->builder, g->vals[in->call.env], 1, "calle");
            }
            for (uint32_t i = 0; i < in->call.arg_count; i++) {
                ir_val_t v = fn->args.items[in->call.arg_start + i];
                type_id_t type = callee->slots.items[callee->params[i]].type;
                LLVMValueRef arg = g->vals[v];
                if (lg_passes_address(g, type)) {
                    arg = place_of(g, v);
                    if (arg == nullptr) {
                        arg = lg_entry_alloca(g, lg_llvm_type_of(g, type), "arg");
                        LLVMBuildStore(g->builder, g->vals[v], arg);
                    }
                }
                args[env_argc + i] = arg;
            }
        }
        const char *name = in->type == TYPE_UNIT ? "" : "call";
        if (g->hotswap_mode) {
            if (g->fn_slots == nullptr) {
                lg_fail(g, "invalid hot-swap call target %" PRIu32, in->call.target);
                return;
            }
            LLVMTypeRef callee_ty = g->fn_types[in->call.target];
            if (callee_ty == nullptr) {
                callee_ty = lg_build_fn_type(g, callee);
                if (callee_ty == nullptr) {
                    return;
                }
                g->fn_types[in->call.target] = callee_ty;
            }
            uint32_t slot_id = g->fn_slots[in->call.target];
            char slot_name[32];
            snprintf(slot_name, sizeof slot_name, "xo.slot.%" PRIu32, slot_id);
            LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(g->ctx, 0);
            LLVMValueRef slot_gv = LLVMGetNamedGlobal(g->mod, slot_name);
            if (slot_gv == nullptr) {
                slot_gv = LLVMAddGlobal(g->mod, ptr_ty, slot_name);
                LLVMSetLinkage(slot_gv, LLVMExternalLinkage);
            }
            LLVMValueRef fp = LLVMBuildLoad2(g->builder, ptr_ty, slot_gv, "slotfn");
            LLVMSetOrdering(fp, LLVMAtomicOrderingAcquire);
            LLVMSetAlignment(fp, (unsigned)sizeof(void *));
            out = LLVMBuildCall2(g->builder, callee_ty, fp, args, total_argc, name);
            break;
        }
        if (g->per_fn_mode) {
            if (!lg_declare_fn(g, callee)) {
                return;
            }
        }
        out = LLVMBuildCall2(g->builder, g->fn_types[in->call.target], g->fn_vals[in->call.target],
                             args, total_argc, name);
        break;
    }
    case IR_CALL_INDIRECT: {
        const closure_sig_t *cs = type_closure_sig(g->ir->types, in->aux_type);
        if (cs == nullptr) {
            lg_fail(g, "invalid closure signature for call.indirect");
            return;
        }
        LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(g->ctx, 0);
        LLVMTypeRef ret_ty = lg_llvm_type_of(g, cs->ret);
        if (ret_ty == nullptr) {
            return;
        }
        unsigned total_argc = 1u + cs->nparams;
        LLVMTypeRef *ptys = arena_alloc(g->arena, total_argc * sizeof *ptys);
        LLVMValueRef *args = arena_alloc(g->arena, total_argc * sizeof *args);
        if (ptys == nullptr || args == nullptr) {
            g->oom = true;
            return;
        }
        LLVMValueRef cl_val = g->vals[in->call_indirect.callee];
        LLVMValueRef fp = LLVMBuildExtractValue(g->builder, cl_val, 0, "icfp");
        LLVMValueRef env = LLVMBuildExtractValue(g->builder, cl_val, 1, "icenv");
        ptys[0] = ptr_ty;
        args[0] = env;
        for (uint32_t i = 0; i < cs->nparams; i++) {
            ptys[1 + i] = lg_llvm_type_of(g, cs->params[i]);
            if (ptys[1 + i] == nullptr) {
                return;
            }
            args[1 + i] = g->vals[fn->args.items[in->call_indirect.arg_start + i]];
        }
        LLVMTypeRef fn_ty = LLVMFunctionType(ret_ty, ptys, total_argc, 0);
        const char *name = cs->ret == TYPE_UNIT ? "" : "icall";
        out = LLVMBuildCall2(g->builder, fn_ty, fp, args, total_argc, name);
        break;
    }
    case IR_SPAWN: {
        uint32_t target_id = in->spawn.target;
        if (target_id >= g->ir->fns.len) {
            lg_fail(g, "invalid spawn target %" PRIu32, target_id);
            return;
        }
        const ir_fn_t *target = &g->ir->fns.items[target_id];
        LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(g->ctx, 0);
        LLVMTypeRef i64_ty = LLVMInt64TypeInContext(g->ctx);
        LLVMValueRef env_ptr = LLVMConstNull(ptr_ty);
        if (in->spawn.arg_count > 0) {
            LLVMTypeRef env_ty = lg_build_env_type(g, target);
            LLVMTargetDataRef dl = lg_get_alloc_datalayout(g);
            if (env_ty == nullptr || dl == nullptr) {
                return;
            }
            uint64_t size = LLVMABISizeOfType(dl, env_ty);
            if (size == 0) {
                size = 1;
            }
            uint64_t align = LLVMABIAlignmentOfType(dl, env_ty);
            if (align == 0) {
                align = 1;
            }
            LLVMValueRef drop_fn = lg_get_env_drop_fn(g, target_id);
            if (drop_fn == nullptr) {
                return;
            }
            LLVMTypeRef rparams[3] = {i64_ty, i64_ty, ptr_ty};
            LLVMTypeRef rfn_ty = nullptr;
            LLVMValueRef rfn = lg_get_rt_fn(g->mod, g->ctx, "xo_rc_alloc", ptr_ty,
                                            rparams, 3, &rfn_ty);
            LLVMValueRef rargs[3] = {
                LLVMConstInt(i64_ty, size, 0),
                LLVMConstInt(i64_ty, align, 0),
                drop_fn,
            };
            env_ptr = LLVMBuildCall2(g->builder, rfn_ty, rfn, rargs, 3, "tenv");
            for (uint32_t c = 0; c < in->spawn.arg_count; c++) {
                ir_val_t cv = fn->args.items[in->spawn.arg_start + c];
                LLVMValueRef fp = LLVMBuildStructGEP2(g->builder, env_ty, env_ptr, c, "tecp");
                LLVMBuildStore(g->builder, g->vals[cv], fp);
            }
        }
        LLVMValueRef runner = lg_get_task_runner(g, target_id);
        if (runner == nullptr) {
            return;
        }
        LLVMTypeRef sparams[2] = {ptr_ty, ptr_ty};
        LLVMTypeRef sfn_ty = nullptr;
        LLVMValueRef sfn = lg_get_rt_fn(g->mod, g->ctx, "xo_task_spawn", ptr_ty,
                                        sparams, 2, &sfn_ty);
        LLVMValueRef sargs[2] = {runner, env_ptr};
        out = LLVMBuildCall2(g->builder, sfn_ty, sfn, sargs, 2, "taskh");
        break;
    }
    case IR_JOIN: {
        const task_sig_t *ts = type_task_sig(g->ir->types, in->aux_type);
        if (ts == nullptr) {
            lg_fail(g, "join missing task handle signature");
            return;
        }
        LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(g->ctx, 0);
        LLVMTypeRef i8_ty = LLVMInt8TypeInContext(g->ctx);
        LLVMTypeRef i64_ty = LLVMInt64TypeInContext(g->ctx);
        uint64_t ok_sz = 0;
        if (ts->ok != TYPE_NONE && ts->ok != TYPE_UNIT && ts->ok != TYPE_NEVER &&
            !type_is_sentinel(ts->ok)) {
            LLVMTargetDataRef dl = lg_get_alloc_datalayout(g);
            LLVMTypeRef olt = lg_llvm_type_of(g, ts->ok);
            if (dl != nullptr && olt != nullptr) {
                ok_sz = LLVMABISizeOfType(dl, olt);
            }
        }
        uint64_t err_sz = lg_type_max_leaf_size(g, ts->err);
        uint64_t buf_sz = ok_sz > err_sz ? ok_sz : err_sz;

        LLVMBasicBlockRef entry = LLVMGetEntryBasicBlock(g->cur_fn);
        LLVMValueRef first = LLVMGetFirstInstruction(entry);
        LLVMBuilderRef eb = LLVMCreateBuilderInContext(g->ctx);
        if (first != nullptr) {
            LLVMPositionBuilderBefore(eb, first);
        } else {
            LLVMPositionBuilderAtEnd(eb, entry);
        }
        LLVMValueRef buf_ptr = LLVMConstNull(ptr_ty);
        if (buf_sz > 0) {
            buf_ptr = LLVMBuildAlloca(eb, LLVMArrayType2(i8_ty, buf_sz), "jbuf");
            LLVMSetAlignment(buf_ptr, (unsigned)alignof(max_align_t));
        }
        LLVMValueRef hash_slot = LLVMBuildAlloca(eb, i64_ty, "jhash");
        LLVMValueRef res_slot = nullptr;
        LLVMTypeRef res_llvm_ty = nullptr;
        if (ts->ok != TYPE_NEVER && ts->err != TYPE_NEVER) {
            res_llvm_ty = lg_llvm_type_of(g, in->type);
            if (res_llvm_ty != nullptr) {
                res_slot = LLVMBuildAlloca(eb, res_llvm_ty, "jres");
            }
        }
        LLVMDisposeBuilder(eb);

        LLVMTypeRef jparams[4] = {ptr_ty, ptr_ty, i64_ty, ptr_ty};
        LLVMTypeRef jfn_ty = nullptr;
        LLVMValueRef jfn = lg_get_rt_fn(g->mod, g->ctx, "xo_task_join", i8_ty,
                                        jparams, 4, &jfn_ty);
        LLVMValueRef jargs[4] = {
            g->vals[in->unop.operand],
            buf_ptr,
            LLVMConstInt(i64_ty, buf_sz, 0),
            hash_slot,
        };
        LLVMValueRef status = LLVMBuildCall2(g->builder, jfn_ty, jfn, jargs, 4, "jstat");

        if (ts->err == TYPE_NEVER) {
            if (ts->ok != TYPE_UNIT && ts->ok != TYPE_NEVER) {
                LLVMTypeRef olt = lg_llvm_type_of(g, ts->ok);
                out = olt != nullptr ? LLVMBuildLoad2(g->builder, olt, buf_ptr, "jok") : nullptr;
            }
        } else if (ts->ok == TYPE_NEVER) {
            if (ts->err != TYPE_UNIT) {
                LLVMValueRef hv = LLVMBuildLoad2(g->builder, i64_ty, hash_slot, "jhv");
                out = lg_decode_leaf_into_type(g, ts->err, buf_ptr, hv);
            }
        } else if (res_slot != nullptr && res_llvm_ty != nullptr) {
            LLVMBuildStore(g->builder, LLVMConstNull(res_llvm_ty), res_slot);
            LLVMValueRef is_ok = LLVMBuildICmp(g->builder, LLVMIntEQ, status,
                                               LLVMConstInt(i8_ty, XO_TASK_OK, 0), "jisok");
            LLVMBasicBlockRef ok_bb = LLVMAppendBasicBlockInContext(g->ctx, g->cur_fn, "join.okv");
            LLVMBasicBlockRef err_bb = LLVMAppendBasicBlockInContext(g->ctx, g->cur_fn, "join.errv");
            LLVMBasicBlockRef done_bb = LLVMAppendBasicBlockInContext(g->ctx, g->cur_fn, "join.done");
            LLVMBuildCondBr(g->builder, is_ok, ok_bb, err_bb);

            LLVMPositionBuilderAtEnd(g->builder, ok_bb);
            LLVMBuildStore(g->builder, LLVMConstInt(i8_ty, 0, 0),
                           LLVMBuildStructGEP2(g->builder, res_llvm_ty, res_slot, 0, "joktp"));
            if (ts->ok != TYPE_UNIT) {
                LLVMTypeRef olt = lg_llvm_type_of(g, ts->ok);
                LLVMValueRef ov = LLVMBuildLoad2(g->builder, olt, buf_ptr, "jokv");
                LLVMBuildStore(g->builder, ov,
                               LLVMBuildStructGEP2(g->builder, res_llvm_ty, res_slot, 1, "jokpp"));
            }
            LLVMBuildBr(g->builder, done_bb);

            LLVMPositionBuilderAtEnd(g->builder, err_bb);
            LLVMBuildStore(g->builder, LLVMConstInt(i8_ty, 1, 0),
                           LLVMBuildStructGEP2(g->builder, res_llvm_ty, res_slot, 0, "jerrtp"));
            if (ts->err != TYPE_UNIT) {
                LLVMValueRef hv = LLVMBuildLoad2(g->builder, i64_ty, hash_slot, "jhv");
                LLVMValueRef ev = lg_decode_leaf_into_type(g, ts->err, buf_ptr, hv);
                LLVMBuildStore(g->builder, ev,
                               LLVMBuildStructGEP2(g->builder, res_llvm_ty, res_slot, 1, "jerrpp"));
            }
            LLVMBuildBr(g->builder, done_bb);

            LLVMPositionBuilderAtEnd(g->builder, done_bb);
            out = LLVMBuildLoad2(g->builder, res_llvm_ty, res_slot, "jresv");
        }
        break;
    }
    case IR_JOIN_FRAME_ENTER: {
        LLVMValueRef jf = lg_find_join_frame_alloca(g, in->scope_id);
        if (jf == nullptr) {
            lg_fail(g, "IR_JOIN_FRAME_ENTER missing entry alloca for frame %" PRIu32, in->scope_id);
            return;
        }
        LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(g->ctx, 0);
        LLVMTypeRef fn_ty = nullptr;
        LLVMValueRef jfn = lg_get_rt_helper(g->mod, g->ctx, "xo_task_frame_enter",
                                            &ptr_ty, 1, &fn_ty);
        LLVMBuildCall2(g->builder, fn_ty, jfn, &jf, 1, "");
        return;
    }
    case IR_JOIN_FRAME_EXIT: {
        LLVMValueRef jf = lg_find_join_frame_alloca(g, in->scope_id);
        if (jf == nullptr) {
            lg_fail(g, "IR_JOIN_FRAME_EXIT missing entry alloca for frame %" PRIu32, in->scope_id);
            return;
        }
        LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(g->ctx, 0);
        if (in->type == TYPE_UNIT) {
            LLVMTypeRef fn_ty = nullptr;
            LLVMValueRef jfn = lg_get_rt_helper(g->mod, g->ctx, "xo_task_frame_exit_discard",
                                                &ptr_ty, 1, &fn_ty);
            LLVMBuildCall2(g->builder, fn_ty, jfn, &jf, 1, "");
            return;
        }
        const result_sig_t *rs = type_result_sig(g->ir->types, in->type);
        if (rs == nullptr) {
            lg_fail(g, "IR_JOIN_FRAME_EXIT expected result type");
            return;
        }
        LLVMTypeRef i8_ty = LLVMInt8TypeInContext(g->ctx);
        LLVMTypeRef i64_ty = LLVMInt64TypeInContext(g->ctx);
        LLVMTypeRef res_llvm_ty = lg_llvm_type_of(g, in->type);
        uint64_t buf_sz = lg_type_max_leaf_size(g, rs->err);

        LLVMBasicBlockRef entry = LLVMGetEntryBasicBlock(g->cur_fn);
        LLVMValueRef first = LLVMGetFirstInstruction(entry);
        LLVMBuilderRef eb = LLVMCreateBuilderInContext(g->ctx);
        if (first != nullptr) {
            LLVMPositionBuilderBefore(eb, first);
        } else {
            LLVMPositionBuilderAtEnd(eb, entry);
        }
        LLVMValueRef buf_ptr = LLVMConstNull(ptr_ty);
        if (buf_sz > 0) {
            buf_ptr = LLVMBuildAlloca(eb, LLVMArrayType2(i8_ty, buf_sz), "jfbuf");
            LLVMSetAlignment(buf_ptr, (unsigned)alignof(max_align_t));
        }
        LLVMValueRef hash_slot = LLVMBuildAlloca(eb, i64_ty, "jfhash");
        LLVMValueRef res_slot = LLVMBuildAlloca(eb, res_llvm_ty, "jfres");
        LLVMDisposeBuilder(eb);

        LLVMTypeRef fparams[4] = {ptr_ty, ptr_ty, i64_ty, ptr_ty};
        LLVMTypeRef ffn_ty = nullptr;
        LLVMValueRef ffn = lg_get_rt_fn(g->mod, g->ctx, "xo_task_frame_exit", i8_ty,
                                        fparams, 4, &ffn_ty);
        LLVMValueRef fargs[4] = {jf, buf_ptr, LLVMConstInt(i64_ty, buf_sz, 0), hash_slot};
        LLVMValueRef failed = LLVMBuildCall2(g->builder, ffn_ty, ffn, fargs, 4, "jffail");

        LLVMBuildStore(g->builder, LLVMConstNull(res_llvm_ty), res_slot);
        LLVMValueRef is_ok = LLVMBuildICmp(g->builder, LLVMIntEQ, failed,
                                           LLVMConstInt(i8_ty, 0, 0), "jfisok");
        LLVMBasicBlockRef ok_bb = LLVMAppendBasicBlockInContext(g->ctx, g->cur_fn, "jf.ok");
        LLVMBasicBlockRef err_bb = LLVMAppendBasicBlockInContext(g->ctx, g->cur_fn, "jf.err");
        LLVMBasicBlockRef done_bb = LLVMAppendBasicBlockInContext(g->ctx, g->cur_fn, "jf.done");
        LLVMBuildCondBr(g->builder, is_ok, ok_bb, err_bb);

        LLVMPositionBuilderAtEnd(g->builder, ok_bb);
        LLVMBuildStore(g->builder, LLVMConstInt(i8_ty, 0, 0),
                       LLVMBuildStructGEP2(g->builder, res_llvm_ty, res_slot, 0, "jfoktp"));
        LLVMBuildBr(g->builder, done_bb);

        LLVMPositionBuilderAtEnd(g->builder, err_bb);
        LLVMBuildStore(g->builder, LLVMConstInt(i8_ty, 1, 0),
                       LLVMBuildStructGEP2(g->builder, res_llvm_ty, res_slot, 0, "jferrtp"));
        if (rs->err != TYPE_UNIT) {
            LLVMValueRef hv = LLVMBuildLoad2(g->builder, i64_ty, hash_slot, "jfhv");
            LLVMValueRef ev = lg_decode_leaf_into_type(g, rs->err, buf_ptr, hv);
            LLVMBuildStore(g->builder, ev,
                           LLVMBuildStructGEP2(g->builder, res_llvm_ty, res_slot, 1, "jferrpp"));
        }
        LLVMBuildBr(g->builder, done_bb);

        LLVMPositionBuilderAtEnd(g->builder, done_bb);
        out = LLVMBuildLoad2(g->builder, res_llvm_ty, res_slot, "jfresv");
        break;
    }
    case IR_UNION_WRAP: {
        LLVMTypeRef sum_ty = lg_llvm_type_of(g, in->type);
        if (sum_ty == nullptr) {
            return;
        }
        /* Place temp alloca in the entry block so loops stay O(1) stack and SROA promotes it. */
        LLVMBasicBlockRef entry = LLVMGetEntryBasicBlock(g->cur_fn);
        LLVMValueRef first = LLVMGetFirstInstruction(entry);
        LLVMBuilderRef eb = LLVMCreateBuilderInContext(g->ctx);
        if (first != nullptr) {
            LLVMPositionBuilderBefore(eb, first);
        } else {
            LLVMPositionBuilderAtEnd(eb, entry);
        }
        LLVMValueRef slot = LLVMBuildAlloca(eb, sum_ty, "uwrap");
        LLVMDisposeBuilder(eb);
        LLVMBuildStore(g->builder, LLVMConstNull(sum_ty), slot);
        LLVMValueRef tag_ptr = LLVMBuildStructGEP2(g->builder, sum_ty, slot, 0, "utagp");
        LLVMTypeRef i8_ty = LLVMInt8TypeInContext(g->ctx);
        if (in->union_op.variant_idx == UINT32_MAX) {
            const union_sig_t *us = type_union_sig(g->ir->types, in->aux_type);
            if (us == nullptr || us->nvariants == 0) {
                return;
            }
            LLVMValueRef src_val = g->vals[in->union_op.operand];
            LLVMValueRef src_tag = LLVMBuildExtractValue(g->builder, src_val, 0, "ustag");
            uint32_t last_dst =
                type_union_variant_index(g->ir->types, in->type, us->variants[us->nvariants - 1]);
            LLVMValueRef dst_tag = LLVMConstInt(i8_ty, last_dst, 0);
            for (uint32_t v = us->nvariants - 1; v-- > 0;) {
                uint32_t didx =
                    type_union_variant_index(g->ir->types, in->type, us->variants[v]);
                LLVMValueRef eq = LLVMBuildICmp(g->builder, LLVMIntEQ, src_tag,
                                                LLVMConstInt(i8_ty, v, 0), "uteq");
                dst_tag = LLVMBuildSelect(g->builder, eq, LLVMConstInt(i8_ty, didx, 0), dst_tag,
                                          "utsel");
            }
            LLVMBuildStore(g->builder, dst_tag, tag_ptr);
            LLVMValueRef pay_ptr = LLVMBuildStructGEP2(g->builder, sum_ty, slot, 1, "upayp");
            LLVMBuildStore(g->builder, LLVMBuildExtractValue(g->builder, src_val, 1, "uspay"),
                           pay_ptr);
        } else {
            LLVMBuildStore(g->builder, LLVMConstInt(i8_ty, in->union_op.variant_idx, 0), tag_ptr);
            if (in->aux_type != TYPE_UNIT) {
                LLVMValueRef pay_ptr = LLVMBuildStructGEP2(g->builder, sum_ty, slot, 1, "upayp");
                LLVMBuildStore(g->builder, g->vals[in->union_op.operand], pay_ptr);
            }
        }
        out = LLVMBuildLoad2(g->builder, sum_ty, slot, "uval");
        break;
    }
    case IR_UNION_TAG:
        out = LLVMBuildExtractValue(g->builder, g->vals[in->unop.operand], 0, "utag");
        break;
    case IR_UNION_UNWRAP: {
        LLVMTypeRef sum_ty = lg_llvm_type_of(g, in->aux_type);
        LLVMTypeRef vty = lg_llvm_type_of(g, in->type);
        if (sum_ty == nullptr || vty == nullptr) {
            return;
        }
        LLVMBasicBlockRef entry = LLVMGetEntryBasicBlock(g->cur_fn);
        LLVMValueRef first = LLVMGetFirstInstruction(entry);
        LLVMBuilderRef eb = LLVMCreateBuilderInContext(g->ctx);
        if (first != nullptr) {
            LLVMPositionBuilderBefore(eb, first);
        } else {
            LLVMPositionBuilderAtEnd(eb, entry);
        }
        LLVMValueRef slot = LLVMBuildAlloca(eb, sum_ty, "uunwrap");
        LLVMDisposeBuilder(eb);
        LLVMBuildStore(g->builder, g->vals[in->union_op.operand], slot);
        LLVMValueRef pay_ptr = LLVMBuildStructGEP2(g->builder, sum_ty, slot, 1, "upayp");
        out = LLVMBuildLoad2(g->builder, vty, pay_ptr, "upay");
        break;
    }
    case IR_PRINT:
        if ((in->flags & IR_F_STDERR) != 0) {
            LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(g->ctx, 0);
            LLVMTypeRef init_ty = nullptr;
            LLVMValueRef init_fn =
                lg_get_rt_helper(g->mod, g->ctx, "xo_strbuf_init", &ptr_ty, 1, &init_ty);
            LLVMBuildCall2(g->builder, init_ty, init_fn, &g->strbuf_alloca, 1, "");
            lg_emit_fmt_value(g->arena, g->ctx, g->mod, g->builder, g->strbuf_alloca,
                              g->ir->types, g->shape_descs, g->nshape_descs,
                              in->aux_type, g->vals[in->unop.operand], false,
                              &g->error, &g->oom);
            LLVMTypeRef ep_ty = nullptr;
            LLVMValueRef ep_fn = lg_get_rt_helper(g->mod, g->ctx, "xo_strbuf_eprint_destroy",
                                                  &ptr_ty, 1, &ep_ty);
            LLVMBuildCall2(g->builder, ep_ty, ep_fn, &g->strbuf_alloca, 1, "");
            return;
        }
        lg_emit_print_value(g->arena, g->ctx, g->mod, g->builder, g->ir->types, g->shape_descs,
                         g->nshape_descs, in->aux_type, g->vals[in->unop.operand],
                         &g->error, &g->oom);
        return;
    case IR_SLEEP_MS: {
        LLVMTypeRef i64_ty = LLVMInt64TypeInContext(g->ctx);
        LLVMTypeRef fn_ty = nullptr;
        LLVMValueRef sfn = lg_get_rt_helper(g->mod, g->ctx, "xo_sleep_ms", &i64_ty, 1, &fn_ty);
        LLVMValueRef arg = g->vals[in->unop.operand];
        LLVMBuildCall2(g->builder, fn_ty, sfn, &arg, 1, "");
        return;
    }
    case IR_NOW_MS: {
        LLVMTypeRef i64_ty = LLVMInt64TypeInContext(g->ctx);
        LLVMTypeRef fn_ty = nullptr;
        LLVMValueRef nfn = lg_get_rt_fn(g->mod, g->ctx, "xo_now_ms", i64_ty, nullptr, 0, &fn_ty);
        out = LLVMBuildCall2(g->builder, fn_ty, nfn, nullptr, 0, "nowms");
        break;
    }
    case IR_CHECK: {
        const ir_clause_t *clause = &g->ir->clauses.items[in->check.clause];
        LLVMValueRef msg = lg_get_str_const(g, clause->msg);
        if (msg == nullptr) {
            return;
        }
        LLVMBasicBlockRef fail_bb =
            LLVMAppendBasicBlockInContext(g->ctx, g->cur_fn, "contract.fail");
        LLVMBasicBlockRef ok_bb = LLVMAppendBasicBlockInContext(g->ctx, g->cur_fn, "ok");
        LLVMBuildCondBr(g->builder, g->vals[in->check.operand], ok_bb, fail_bb);

        LLVMPositionBuilderAtEnd(g->builder, fail_bb);
        LLVMTypeRef params[2] = {LLVMPointerTypeInContext(g->ctx, 0),
                                 LLVMInt64TypeInContext(g->ctx)};
        LLVMTypeRef fn_ty = nullptr;
        LLVMValueRef ffn = lg_get_rt_helper(g->mod, g->ctx, "xo_rt_contract_fail", params, 2,
                                            &fn_ty);
        LLVMValueRef args[2] = {LLVMBuildExtractValue(g->builder, msg, 0, "cmsg"),
                                LLVMBuildExtractValue(g->builder, msg, 1, "clen")};
        LLVMBuildCall2(g->builder, fn_ty, ffn, args, 2, "");
        LLVMBuildUnreachable(g->builder);

        LLVMPositionBuilderAtEnd(g->builder, ok_bb);
        return;
    }
    case IR_SCOPE_ENTER:
    case IR_SCOPE_EXIT:
        return;
    case IR_REGION_ENTER: {
        LLVMValueRef reg = lg_find_region_alloca(g, in->scope_id);
        if (reg == nullptr) {
            lg_fail(g, "IR_REGION_ENTER missing entry alloca for scope %" PRIu32, in->scope_id);
            return;
        }
        LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(g->ctx, 0);
        LLVMTypeRef fn_ty = nullptr;
        LLVMValueRef rfn = lg_get_rt_helper(g->mod, g->ctx, "xo_region_init", &ptr_ty, 1, &fn_ty);
        LLVMBuildCall2(g->builder, fn_ty, rfn, &reg, 1, "");
        return;
    }
    case IR_REGION_EXIT: {
        LLVMValueRef reg = lg_find_region_alloca(g, in->scope_id);
        if (reg == nullptr) {
            lg_fail(g, "IR_REGION_EXIT missing entry alloca for scope %" PRIu32, in->scope_id);
            return;
        }
        LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(g->ctx, 0);
        LLVMTypeRef fn_ty = nullptr;
        LLVMValueRef rfn = lg_get_rt_helper(g->mod, g->ctx, "xo_region_destroy", &ptr_ty, 1, &fn_ty);
        LLVMBuildCall2(g->builder, fn_ty, rfn, &reg, 1, "");
        return;
    }
    }

    if (in->result != IR_VAL_NONE) {
        g->vals[in->result] = out;
    }
}

