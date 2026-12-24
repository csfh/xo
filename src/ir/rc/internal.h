/*
 * ir/rc/internal.h - Shared helpers for `may_be_rc` analysis and RC op
 * insertion.
 */

#ifndef XO_IR_RC_INTERNAL_H
#define XO_IR_RC_INTERNAL_H

#include "ir/rc.h"

/* One use of a value by an instruction, which borrows it or takes a count of it. */
typedef struct rc_use_t {
    ir_val_t val;
    bool takes;
} rc_use_t;

typedef array_t(rc_use_t) rc_use_array_t;

/* Whether the caller or a closure keeps the count of what is in a slot. */
bool rc_param_is_borrowed(const ir_fn_t *fn, const bool *const *param_borrowed,
                          ir_slot_id_t slot);
/* Lists the values that an instruction uses. Returns false when out of memory. */
[[nodiscard]] bool rc_inst_uses(arena_t *arena, const ir_module_t *mod, const ir_fn_t *fn,
                                const ir_inst_t *in, const bool *const *param_borrowed,
                                rc_use_array_t *uses);
bool rc_inst_may_clobber_slot(const ir_inst_t *in, ir_slot_id_t s);
bool rc_inst_may_change_list(const ir_inst_t *in);
bool rc_compute_may_be_rc(arena_t *arena, const ir_module_t *mod,
                          bool ***val_rc_out, bool ***slot_rc_out);

#endif
