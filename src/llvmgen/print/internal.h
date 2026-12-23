/*
 * llvmgen/print/internal.h - Shared helpers for value printing and string
 * interpolation formatters.
 */

#ifndef XO_LLVMGEN_PRINT_INTERNAL_H
#define XO_LLVMGEN_PRINT_INTERNAL_H

#include "llvmgen/internal.h"

void lg_pf_emit_write_str(LLVMModuleRef mod, LLVMContextRef ctx, LLVMBuilderRef builder,
                           const char *s);
void lg_pf_emit_sb_str(LLVMModuleRef mod, LLVMContextRef ctx, LLVMBuilderRef builder,
                        LLVMValueRef sb, const char *s);
LLVMValueRef lg_pf_shape_printer_raw(arena_t *arena, LLVMContextRef ctx, LLVMModuleRef mod,
                                           const type_table_t *types,
                                           const llvmgen_shape_t *shapes, uint32_t nshapes,
                                           shape_id_t sid, const char **err_out, bool *oom_out);
LLVMValueRef lg_pf_list_printer_raw(arena_t *arena, LLVMContextRef ctx, LLVMModuleRef mod,
                                    const type_table_t *types, const llvmgen_shape_t *shapes,
                                    uint32_t nshapes, type_id_t list_ty,
                                    const char **err_out, bool *oom_out);
LLVMValueRef lg_pf_shape_fmt_raw(arena_t *arena, LLVMContextRef ctx, LLVMModuleRef mod,
                                       const type_table_t *types,
                                       const llvmgen_shape_t *shapes, uint32_t nshapes,
                                       shape_id_t sid, const char **err_out, bool *oom_out);
LLVMValueRef lg_pf_list_fmt_raw(arena_t *arena, LLVMContextRef ctx, LLVMModuleRef mod,
                                      const type_table_t *types,
                                      const llvmgen_shape_t *shapes, uint32_t nshapes,
                                      type_id_t list_ty, const char **err_out, bool *oom_out);
LLVMValueRef lg_pf_sum_printer_raw(arena_t *arena, LLVMContextRef ctx, LLVMModuleRef mod,
                                   const type_table_t *types, const llvmgen_shape_t *shapes,
                                   uint32_t nshapes, type_id_t sum_ty,
                                   const char **err_out, bool *oom_out);
LLVMValueRef lg_pf_sum_fmt_raw(arena_t *arena, LLVMContextRef ctx, LLVMModuleRef mod,
                               const type_table_t *types, const llvmgen_shape_t *shapes,
                               uint32_t nshapes, type_id_t sum_ty,
                               const char **err_out, bool *oom_out);
LLVMValueRef lg_pf_tuple_printer_raw(arena_t *arena, LLVMContextRef ctx, LLVMModuleRef mod,
                                     const type_table_t *types, const llvmgen_shape_t *shapes,
                                     uint32_t nshapes, type_id_t tuple_ty,
                                     const char **err_out, bool *oom_out);
LLVMValueRef lg_pf_tuple_fmt_raw(arena_t *arena, LLVMContextRef ctx, LLVMModuleRef mod,
                                 const type_table_t *types, const llvmgen_shape_t *shapes,
                                 uint32_t nshapes, type_id_t tuple_ty,
                                 const char **err_out, bool *oom_out);
LLVMValueRef lg_pf_map_printer_raw(arena_t *arena, LLVMContextRef ctx, LLVMModuleRef mod,
                                   const type_table_t *types, const llvmgen_shape_t *shapes,
                                   uint32_t nshapes, type_id_t map_ty,
                                   const char **err_out, bool *oom_out);
LLVMValueRef lg_pf_map_fmt_raw(arena_t *arena, LLVMContextRef ctx, LLVMModuleRef mod,
                               const type_table_t *types, const llvmgen_shape_t *shapes,
                               uint32_t nshapes, type_id_t map_ty,
                               const char **err_out, bool *oom_out);
LLVMTypeRef lg_pf_type_of_with_nshapes(LLVMContextRef ctx, const type_table_t *types,
                                             uint32_t nshapes, type_id_t id);

#endif
