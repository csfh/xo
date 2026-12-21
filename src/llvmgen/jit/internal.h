/*
 * llvmgen/jit/internal.h - Shared helpers for ORC LLJIT execution and
 * benchmarking.
 */

#ifndef XO_LLVMGEN_JIT_INTERNAL_H
#define XO_LLVMGEN_JIT_INTERNAL_H

#include "llvmgen/internal.h"

int lg_jit_run_exit_code(type_id_t ty, LLVMOrcExecutorAddress addr);
int lg_jit_cmp_u64(const void *a, const void *b);
int lg_jit_mute_stdout_begin(void);
void lg_jit_mute_stdout_end(int saved);
void lg_jit_call_entry_discard(type_id_t ty, bool is_wrapper, LLVMOrcExecutorAddress addr);

#endif
