/*
 * ir/ir.h - Typed control-flow graph (xo IR), verifier, and text dump.
 *
 * Overview
 * --------
 * xo IR sits between `check` and `llvmgen` (`lex -> parse -> check -> ir ->
 * region -> verify -> llvmgen`). It is NOT SSA: locals and parameters live in
 * typed frame slots (`ir_fn_t.slots`), and LLVM `mem2reg`/SROA builds SSA during
 * codegen.
 *
 * Layout choices
 * --------------
 * - Each `ir_fn_t` owns a flat `insts[]` array; each `ir_block_t` stores a
 *   contiguous range `[first_inst, first_inst + inst_count)` plus one
 *   terminator.
 * - Variable-length operands live in flat per-function pools: `args[]` for
 *   `IR_CALL` / `IR_STRUCT_INIT`, and `field_paths[]` for `IR_FIELD_SET`.
 * - Instruction results are `ir_val_t` ids defined once and used only later
 *   in the same basic block. Any value crossing a CFG edge goes through a
 *   frame slot.
 * - Integer division/remainder traps (divisor == 0, signed INT_MIN / -1 and
 *   INT_MIN % -1) remain implicit in `IR_BINOP` so the CFG stays compact and
 *   ready for region inference and BLAKE3 content hashing.
 * - Nested field writes (`~ x.a.b = v`, `~ .a.b = v`) use `IR_FIELD_SET`
 *   with an explicit field-index path from the root slot to the leaf field.
 *
 * Scope markers
 * -------------
 * `IR_SCOPE_ENTER(scope_id)` and `IR_SCOPE_EXIT(scope_id)` bracket every
 * lexical scope in the function using the checker's `scope_id` values. Every
 * control-flow exit edge (`^`, `<`, `>`, or falling off) exits exactly the
 * scopes it leaves so future region inference (Step 3b) needs no AST walk.
 *
 * Dump format
 * -----------
 * ir_print() writes deterministic text:
 *
 *   str <id> "<escaped bytes>"
 *   fn <id> <name>(<arg type>, ...) -> <return type>
 *     slot <id> scope <scope_id> <type> <kind> <name>
 *     block <id> (<label>):
 *       scope.enter <scope_id>
 *       region.enter <scope_id>
 *       %<val> = const.int <type> <decimal>
 *       %<val> = const.float <type> <round-trip>
 *       %<val> = const.bool <`|` or `_`>
 *       %<val> = const.str <str_id>
 *       %<val> = const.unit
 *       %<val> = const.fn <type>
 *       %<val> = alloc <type> [region <scope_id> | rc]
 *       %<val> = list.new <[T]>(%<e0>, ...) [region <scope_id> | rc]
 *       %<val> = list.len %<xs>
 *       %<val> = list.get <T> %<xs>, %<i>
 *       list.set <T> %<xs>, %<i>, %<v>
 *       list.push <T> %<xs>, %<v>
 *       list.reserve <T> %<xs>, %<cap>
 *       %<val> = str.build(<part>, ...) [region <scope_id> | rc]
 *       retain <type> %<val>
 *       release <type> %<val>
 *       release.slot <type> slot <slot_id>
 *       %<val> = ptr.load <type> %<ptr>
 *       ptr.store <type> %<ptr>, %<val>
 *       %<val> = load <type> slot <slot_id>
 *       store slot <slot_id>, %<val>
 *       %<val> = struct.init <shape>(%<v0>, ...)
 *       %<val> = field.get <shape>.<field> %<base>
 *       field.set slot <slot_id>.<f0>..., %<val>
 *       %<val> = binop <op> <op_type> %<lhs>, %<rhs>
 *       %<val> = unop <op> <type> %<operand>
 *       %<val> = cast <src_type> -> <dst_type> %<operand>
 *       %<val> = call fn <fn_id>(%<a0>, ...)
 *       print <type> %<val>
 *       region.exit <scope_id>
 *       scope.exit <scope_id>
 *       br block <target>
 *       cond_br %<cond>, block <then_bb>, block <else_bb>
 *       ret [%<val>]
 *       unreachable
 *
 * `region.enter`/`region.exit` and `alloc` placement suffixes are printed only
 * when present; slot placement (`region <scope_id>` or `rc`) is printed only
 * when not `IR_ALLOC_NONE`. Existing programs with no heap allocations omit
 * all region annotations.
 *
 * String pool bytes are escaped unambiguously (`\\`, `\"`, `\n`, `\r`, `\t`,
 * and `\xHH` for every byte `< 0x20` including NUL or `> 0x7e`), so lengths
 * are always recoverable.
 */

#ifndef XO_IR_IR_H
#define XO_IR_IR_H

#include <stdint.h>
#include <stdio.h>

#include "base/arena.h"
#include "base/array.h"
#include "base/map.h"
#include "base/str.h"
#include "syntax/lexer.h"
#include "types/check.h"

/* Function-local value id produced by a value-yielding instruction. */
typedef uint32_t ir_val_t;

/* No value. */
constexpr ir_val_t IR_VAL_NONE = UINT32_MAX;

/* Function-local basic block id. Block 0 is always entry. */
typedef uint32_t ir_block_id_t;

/* Function-local frame slot id. */
typedef uint32_t ir_slot_id_t;

/* Placement decision assigned by region inference (`ir_infer_regions`). */
typedef enum : uint8_t {
    IR_ALLOC_NONE,   /* unplaced (before inference, or non-heap slot/value) */
    IR_ALLOC_REGION, /* allocated in the bump arena for `alloc_scope` */
    IR_ALLOC_RC,     /* allocated on the refcount fallback heap */
} ir_alloc_kind_t;

/* Instruction opcodes. */
typedef enum : uint8_t {
    IR_CONST_INT,
    IR_CONST_FLOAT,
    IR_CONST_BOOL,
    IR_CONST_STR,
    IR_CONST_UNIT,
    IR_CONST_FN,
    /*
     * Single allocation hook for heap objects (`%v = alloc <type>`).
     * Returns a pointer-like value whose IR type is `<type>` (lowered to an
     * opaque `ptr` in LLVM). Lowering never emits `IR_ALLOC` in Step 3b; unit
     * tests build it directly. Step 3c will emit `IR_ALLOC` for list literals,
     * list growth, and computed (non-literal) strings.
     */
    IR_ALLOC,
    /*
     * List operations. `IR_LIST_NEW` allocates a list header and initial buffer
     * (`ir_inst_allocates()` returns true). `IR_LIST_GET` and `IR_LIST_SET`
     * trap on out-of-bounds or negative indices. `IR_LIST_PUSH` appends and
     * grows using the list's owning region (or `realloc` for RC lists).
     */
    IR_LIST_NEW,
    IR_LIST_LEN,
    IR_LIST_GET,
    IR_LIST_SET,
    IR_LIST_PUSH,
    IR_LIST_RESERVE,
    /*
     * Builds an interpolated (computed) `str` from literal string-pool pieces
     * and formatted hole expressions (`ir_inst_allocates()` returns true).
     */
    IR_STR_BUILD,
    /*
     * Explicit RC ownership operations emitted after region inference.
     * `IR_RETAIN` / `IR_RELEASE` operate on a value; `IR_RELEASE_SLOT`
     * releases any RC value held in a frame slot and zeroes the slot so
     * loop re-entry never double-frees. All are no-ops for NULL owners
     * (static literal strings and region-allocated values).
     */
    IR_RETAIN,
    IR_RELEASE,
    IR_RELEASE_SLOT,
    /*
     * Low-level typed dereference helpers for `IR_ALLOC` pointers (used by
     * Step 3b end-to-end tests and available to Step 3c container lowering).
     */
    IR_PTR_LOAD,
    IR_PTR_STORE,
    IR_LOAD_SLOT,
    IR_STORE_SLOT,
    IR_STRUCT_INIT,
    IR_FIELD_GET,
    IR_FIELD_SET,
    IR_BINOP,
    IR_UNOP,
    IR_CAST,
    IR_CALL,
    IR_PRINT,
    IR_SLEEP_MS,
    IR_NOW_MS,
    IR_SCOPE_ENTER,
    IR_SCOPE_EXIT,
    IR_REGION_ENTER,
    IR_REGION_EXIT,
} ir_op_t;

/* Terminator opcodes. Every basic block ends with exactly one. */
typedef enum : uint8_t {
    IR_TERM_NONE,
    IR_TERM_BR,
    IR_TERM_COND_BR,
    IR_TERM_RET,
    IR_TERM_UNREACHABLE,
} ir_term_kind_t;

/* Instruction flags stored in `ir_inst_t.flags`. */
enum : uint8_t {
    IR_F_UNCHECKED = 1u << 0, /* IR_LIST_{GET,SET}: index proven in bounds */
};

/* One IR instruction inside `ir_fn_t.insts`. */
typedef struct ir_inst_t {
    ir_op_t op;

    /* Operator token for IR_BINOP / IR_UNOP; TOK_EOF otherwise. */
    token_kind_t tok_op;

    /* Bitmask of IR_F_* flags (fits in padding before `result`). */
    uint8_t flags;

    /* Result value id, or IR_VAL_NONE for void/effect instructions. */
    ir_val_t result;

    /* Result type (or TYPE_UNIT / TYPE_NONE for non-value instructions). */
    type_id_t type;

    /* Auxiliary type: operand type for IR_BINOP, src type for IR_CAST, value type for IR_PRINT. */
    type_id_t aux_type;

    union {
        uint64_t ival; /* IR_CONST_INT: two's-complement bit pattern */
        double fval;   /* IR_CONST_FLOAT: value (type distinguishes f32/f64) */
        bool bval;     /* IR_CONST_BOOL */
        uint32_t str_id; /* IR_CONST_STR: index in ir_module_t.strings */
        uint32_t scope_id; /* IR_SCOPE_{ENTER,EXIT}, IR_REGION_{ENTER,EXIT} */
        struct {
            ir_alloc_kind_t kind;
            uint32_t scope_id; /* valid only when kind == IR_ALLOC_REGION; else UINT32_MAX */
        } alloc;               /* IR_ALLOC */
        struct {
            uint32_t arg_start;
            uint32_t arg_count;
            ir_alloc_kind_t kind;
            uint32_t scope_id;
        } list_new;            /* IR_LIST_NEW */
        struct {
            ir_val_t list;
            ir_val_t index;
            ir_val_t val;
            type_id_t index_type;
        } list_set;            /* IR_LIST_SET */
        struct {
            uint32_t part_start;
            uint32_t part_count;
            ir_alloc_kind_t kind;
            uint32_t scope_id;
        } str_build;           /* IR_STR_BUILD */
        struct {
            ir_slot_id_t slot;
            ir_val_t val; /* IR_STORE_SLOT only */
        } slot_op;
        struct {
            shape_id_t shape;
            uint32_t arg_start;
            uint32_t arg_count;
        } struct_init;
        struct {
            ir_val_t base;
            shape_id_t shape;
            uint32_t field_index;
        } field_get;
        struct {
            ir_slot_id_t slot;
            uint32_t path_start;
            uint32_t path_len;
            ir_val_t val;
        } field_set;
        struct {
            ir_val_t lhs;
            ir_val_t rhs;
        } binop;
        struct {
            ir_val_t operand;
        } unop; /* also used by IR_CAST and IR_PRINT */
        struct {
            instance_id_t target;
            uint32_t arg_start;
            uint32_t arg_count;
        } call;
    };
} ir_inst_t;

typedef array_t(ir_inst_t) ir_inst_array_t;

/* Block terminator. */
typedef struct ir_term_t {
    ir_term_kind_t kind;
    ir_val_t cond;           /* IR_TERM_COND_BR */
    ir_val_t ret_val;        /* IR_TERM_RET (IR_VAL_NONE for void/unit) */
    ir_block_id_t target;    /* IR_TERM_BR, or then_bb for IR_TERM_COND_BR */
    ir_block_id_t else_bb;   /* IR_TERM_COND_BR */
} ir_term_t;

/* One basic block in an `ir_fn_t`. */
typedef struct ir_block_t {
    /* Optional human-readable label (e.g. "entry", "if.then"). */
    const char *label;

    /* Range inside `ir_fn_t.insts`. */
    uint32_t first_inst;
    uint32_t inst_count;

    /* Block terminator. */
    ir_term_t term;

    /* True once a terminator has been set. */
    bool has_term;
} ir_block_t;

typedef array_t(ir_block_t) ir_block_array_t;

/* One frame slot in an `ir_fn_t`. */
typedef struct ir_slot_t {
    /* Type of values held in the slot (TYPE_NONE for unused slots). */
    type_id_t type;

    /* Lexical scope id that declared this slot (UINT32_MAX if unused). */
    uint32_t scope_id;

    /* Optional symbol name (empty for unused slots), aliasing source. */
    str_t name;

    /* Declaration sigil (`$`, `~`, `#`, or `param`). */
    bind_kind_t kind;

    /* True when this slot is the implicit receiver `.` of a method. */
    bool is_receiver;

    /* Placement of any heap object(s) held in this slot (`IR_ALLOC_NONE` if none). */
    ir_alloc_kind_t alloc_kind;

    /* Owning region scope when `alloc_kind == IR_ALLOC_REGION`, else UINT32_MAX. */
    uint32_t alloc_scope;
} ir_slot_t;

typedef array_t(ir_slot_t) ir_slot_array_t;

/* One piece of an `IR_STR_BUILD` instruction (literal pool id or hole value). */
typedef struct ir_str_part_t {
    bool is_hole;
    uint32_t str_id;  /* when !is_hole */
    ir_val_t val;     /* when is_hole */
    type_id_t type;   /* when is_hole */
} ir_str_part_t;

typedef array_t(ir_str_part_t) ir_str_part_array_t;

/* One lowered function instance. */
typedef struct ir_fn_t {
    /* Same id as the originating `fn_instance_t` (0 is `<main>`). */
    instance_id_t id;

    /* Display name (`<main>`, bound name, `<shape>.<method>`, or empty). */
    str_t name;

    /* Parameter slot indices (implicit receiver first for methods). */
    ir_slot_id_t *params;
    uint32_t nparams;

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
 * `TYPE_KIND_LIST`, `TYPE_STR`, and any `TYPE_KIND_SHAPE` with an RC-capable
 * field (transitively).
 */
bool ir_type_is_rc_capable(const ir_module_t *mod, type_id_t tid);

/*
 * True when instruction `in` allocates a heap object (`IR_ALLOC`,
 * `IR_LIST_NEW`, or `IR_STR_BUILD`).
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
