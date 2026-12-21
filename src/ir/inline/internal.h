/*
 * ir/inline/internal.h - Shared types and helpers for leaf-function inlining.
 */

#ifndef XO_IR_INLINE_INTERNAL_H
#define XO_IR_INLINE_INTERNAL_H

#include "ir/inline.h"

static constexpr uint32_t INLINE_MAX_INSTS = 32;

typedef struct leaf_info_t {
    bool eligible;
    uint32_t body_start;
    uint32_t body_end;
    bool *param_readonly;
} leaf_info_t;

bool inline_analyze_leaf(arena_t *arena, const ir_fn_t *fn, leaf_info_t *out, bool *oom);
bool inline_block(arena_t *arena, const ir_module_t *mod, ir_fn_t *caller,
                  size_t bb, const leaf_info_t *leaves, bool *did_inline, bool *oom);

#endif
