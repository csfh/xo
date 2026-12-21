/*
 * ir/ir/module.h - Lowered functions, string constants, module container,
 * and core IR query/verify/print entry points.
 */

#ifndef XO_IR_IR_MODULE_H
#define XO_IR_IR_MODULE_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "base/arena.h"
#include "base/array.h"
#include "base/map.h"
#include "base/str.h"
#include "ir/ir/inst.h"

/* One lowered function instance. */
typedef struct ir_fn_t {
    /* Same id as the originating `fn_instance_t` (0 is `<main>`). */
    instance_id_t id;

    /* Display name (`<main>`, bound name, `<shape>.<method>`, or empty). */
    str_t name;

    /* Parameter slot indices (implicit receiver first for methods). */
    ir_slot_id_t *params;
    uint32_t nparams;

    /* Per-parameter borrow flags set by `ir_infer_regions` (length `nparams`, may be NULL). */
    bool *param_borrowed;

    /* Capture slot indices (in fn_info_t.captures order) for capturing closures. */
    ir_slot_id_t *captures;
    uint32_t ncaptures;

    /* Return type (`TYPE_UNIT` when void). */
    type_id_t return_type;

    /* True for methods declared inside `%` / `@` shape blocks. */
    bool is_method;

    /* Owning shape for methods, or SHAPE_NONE. */
    shape_id_t shape;

    /* Implicit receiver slot index (0 for methods), or UINT32_MAX. */
    ir_slot_id_t recv_slot;

    /* True when control may fall off the end (plain method returning `.`). */
    bool falls_off;

    /* All frame slots of this function. */
    ir_slot_array_t slots;

    /* Basic blocks; block 0 is entry. */
    ir_block_array_t blocks;

    /* Flat instruction pool referenced by `ir_block_t`. */
    ir_inst_array_t insts;

    /* Flat operand pools for IR_CALL / IR_STRUCT_INIT / IR_LIST_NEW, IR_FIELD_SET, and IR_STR_BUILD. */
    array_t(ir_val_t) args;
    array_t(uint32_t) field_paths;
    ir_str_part_array_t str_parts;

    /* Total value ids allocated in this function. */
    uint32_t nvalues;
} ir_fn_t;

typedef array_t(ir_fn_t) ir_fn_array_t;

/* One deduplicated string constant in `ir_module_t`. May contain NUL bytes. */
typedef struct ir_str_t {
    const char *ptr;
    uint64_t len;
} ir_str_t;

typedef array_t(ir_str_t) ir_str_array_t;

/* Complete lowered IR module. */
typedef struct ir_module_t {
    arena_t *arena;

    /* Read-only type and shape metadata borrowed from check_t. */
    const type_table_t *types;
    const shape_info_array_t *shapes;
    type_id_t *const *shape_field_types;

    /* AST_FUNCTION node ids that have >0 captures (use `{ ptr, ptr }` ABI even when TYPE_KIND_FN). */
    const node_id_t *cap_fn_nodes;
    uint32_t n_cap_fn_nodes;

    /* Deduplicated string constant pool in first-appearance order. */
    ir_str_array_t strings;
    map_t str_map;

    /* Lowered functions; fns.items[0] is `<main>`. */
    ir_fn_array_t fns;

    /* True when lowering succeeded without allocation failure. */
    bool ok;

    /* True when an arena allocation failed. */
    bool oom;

    /* Arena-allocated error message when !ok && !oom. */
    const char *error;
} ir_module_t;

/* Looks up the resolved type of field `field_index` on shape `sid`. */
type_id_t ir_field_type(const ir_module_t *mod, shape_id_t sid, uint32_t field_index);

/*
 * True when values of type `tid` live on the heap (`TYPE_KIND_LIST`).
 */
bool ir_type_needs_heap(const ir_module_t *mod, type_id_t tid);

/*
 * True when values of type `tid` may hold RC-owned memory at runtime:
 * `TYPE_KIND_LIST`, `TYPE_STR`, `TYPE_KIND_CLOSURE`, and any `TYPE_KIND_SHAPE`
 * with an RC-capable field (transitively).
 */
bool ir_type_is_rc_capable(const ir_module_t *mod, type_id_t tid);

/*
 * True when instruction `in` allocates a heap object (`IR_ALLOC`,
 * `IR_LIST_NEW`, `IR_STR_BUILD`, or `IR_CLOSURE_NEW`).
 */
bool ir_inst_allocates(const ir_inst_t *in);

/* Reads/writes placement metadata uniformly across all allocating instructions. */
ir_alloc_kind_t ir_inst_alloc_kind(const ir_inst_t *in);
uint32_t ir_inst_alloc_scope(const ir_inst_t *in);
void ir_inst_set_alloc(ir_inst_t *in, ir_alloc_kind_t kind, uint32_t scope_id);

/*
 * Verifies structural, SSA-local def-before-use, typing, and CFG scope-stack
 * invariants across every function in `mod`.
 *
 * Appends diagnostics to `diags` (when non-NULL). Returns true when the entire
 * module is valid.
 */
[[nodiscard]] bool ir_verify(const ir_module_t *mod, diag_array_t *diags);

/*
 * Prints a deterministic human-readable dump of `mod` to `out`.
 * See "Dump format" above. Returns true when writing succeeded.
 */
[[nodiscard]] bool ir_print(const ir_module_t *mod, FILE *out);

#endif
