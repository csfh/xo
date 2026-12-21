/*
 * ir/rc/internal.h - Shared helpers for `may_be_rc` analysis and RC op
 * insertion.
 */

#ifndef XO_IR_RC_INTERNAL_H
#define XO_IR_RC_INTERNAL_H

#include "ir/rc.h"

bool rc_param_is_borrowed(const ir_fn_t *fn, const bool *const *param_borrowed,
                          ir_slot_id_t slot);
bool rc_inst_borrows_only_val(const ir_module_t *mod, const ir_fn_t *fn,
                              const ir_inst_t *in, ir_val_t v,
                              const bool *const *param_borrowed);
bool rc_inst_may_clobber_slot(const ir_module_t *mod, const ir_fn_t *fn,
                              const ir_inst_t *in, ir_slot_id_t s,
                              const bool *const *param_borrowed);
bool rc_inst_uses_val(const ir_fn_t *fn, const ir_inst_t *in, ir_val_t v);
bool rc_compute_may_be_rc(arena_t *arena, const ir_module_t *mod,
                          bool ***val_rc_out, bool ***slot_rc_out);

#endif
