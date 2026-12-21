/*
 * ir/bounds/internal.h - Shared helpers for bounds-check elimination and loop
 * versioning passes.
 */

#ifndef XO_IR_BOUNDS_INTERNAL_H
#define XO_IR_BOUNDS_INTERNAL_H

#include "ir/bounds.h"

typedef array_t(ir_slot_id_t) slot_id_array_t;
typedef array_t(ir_block_id_t) block_id_array_t;

/*
 * Records a matched `(block, inst_offset)` pair whose `IR_LIST_GET` or
 * `IR_LIST_SET` instruction may be marked `IR_F_UNCHECKED` inside the cloned
 * fast loop.
 */
typedef struct inst_mark_t {
    ir_block_id_t orig_bb;
    uint32_t offset;
} inst_mark_t;

typedef array_t(inst_mark_t) inst_mark_array_t;

bool bounds_is_label(const ir_block_t *blk, const char *name);
bool bounds_slot_is_written(const ir_inst_t *in, ir_slot_id_t slot);
ir_slot_id_t bounds_trace_load_slot(const ir_fn_t *fn, uint32_t first, uint32_t limit,
                                    ir_val_t val);
ir_val_t bounds_emit_inst(arena_t *arena, ir_fn_t *fn, ir_inst_t in, bool yields_val, bool *oom);
ir_val_t bounds_emit_to_ui64(arena_t *arena, ir_fn_t *fn, ir_val_t v, type_id_t src_ty, bool *oom);
bool bounds_add_unique_slot(arena_t *arena, slot_id_array_t *out, ir_slot_id_t slot, bool *oom);

/* Emits a `ver.guard` block checking `(ui64)idx < (ui64)xs.len`. */
[[nodiscard]] bool bounds_emit_guard_lt_len(arena_t *arena, ir_fn_t *fn,
                                            ir_slot_id_t idx_slot, type_id_t idx_ty,
                                            bool idx_is_const, uint64_t idx_const,
                                            ir_slot_id_t list_slot,
                                            ir_block_id_t ok_bb, ir_block_id_t fail_bb,
                                            bool *oom);

/* Emits a `ver.guard` block checking `slot_a == slot_b` on integer type `ty`. */
[[nodiscard]] bool bounds_emit_guard_eq_slot(arena_t *arena, ir_fn_t *fn,
                                             ir_slot_id_t slot_a, ir_slot_id_t slot_b,
                                             type_id_t ty,
                                             ir_block_id_t ok_bb, ir_block_id_t fail_bb,
                                             bool *oom);

/*
 * Clones `orig_bbs` into fresh `ver.*` blocks appended to `fn->blocks`,
 * remapping block-local values, operand pools, and intra-loop branch targets.
 * Instructions listed in `marks` get `IR_F_UNCHECKED` only in the fast clone.
 */
[[nodiscard]] bool bounds_clone_loop_unchecked(arena_t *arena, ir_fn_t *fn,
                                               const block_id_array_t *orig_bbs,
                                               const inst_mark_array_t *marks,
                                               ir_block_id_t *fast_entry_out, bool *oom);

/* Pass 2: Range `for-in` loop versioning (including monotonic secondary cursors). */
typedef struct cursor_info_t {
    ir_slot_id_t slot;
    ir_block_id_t inc_bb;
    uint32_t inc_off;
    bool used;
} cursor_info_t;

typedef array_t(cursor_info_t) cursor_array_t;

bool bounds_reachable_in_body(arena_t *arena, const ir_fn_t *fn, const bool *in_set,
                              size_t nblocks, ir_block_id_t start_bb, ir_block_id_t target_bb,
                              ir_block_id_t latch_bb, ir_block_id_t inc_bb, bool *oom);
bool bounds_list_slot_clobbered(const ir_fn_t *fn, const block_id_array_t *loop_bbs,
                                ir_slot_id_t lslot);
bool bounds_check_monotonic_cursor(arena_t *arena, const ir_fn_t *fn,
                                   const block_id_array_t *loop_bbs, const bool *in_set,
                                   size_t nblocks, ir_block_id_t latch_bb, ir_block_id_t inc_bb,
                                   ir_slot_id_t cand_slot, type_id_t elem_ty,
                                   cursor_info_t *out, bool *oom);

[[nodiscard]] bool bounds_version_range_loops(arena_t *arena, const ir_module_t *mod,
                                              ir_fn_t *fn, bool *oom);

/* Pass 3: Single-block `i64` counter `while` loop versioning. */
[[nodiscard]] bool bounds_version_counter_loops(arena_t *arena, const ir_module_t *mod,
                                                ir_fn_t *fn, bool *oom);

#endif
