/*
 * ir/ir/inst.h - IR instructions, terminators, basic blocks, frame slots,
 * and string-interpolation parts.
 */

#ifndef XO_IR_IR_INST_H
#define XO_IR_IR_INST_H

#include <stdbool.h>
#include <stdint.h>

#include "base/array.h"
#include "base/str.h"
#include "ir/ir/types.h"
#include "syntax/lexer.h"
#include "types/check.h"
#include "types/rtcall.h"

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

    /*
     * The source node the instruction was lowered from, for verification
     * reports; NODE_NONE when there is none. Never printed or hashed.
     */
    node_id_t node;

    union {
        uint64_t ival; /* IR_CONST_INT: two's-complement bit pattern */
        double fval;   /* IR_CONST_FLOAT: value (type distinguishes f32/f64) */
        bool bval;     /* IR_CONST_BOOL */
        uint32_t str_id; /* IR_CONST_STR: index in ir_module_t.strings */
        uint32_t scope_id; /* IR_SCOPE_{ENTER,EXIT}, IR_REGION_{ENTER,EXIT}, IR_JOIN_FRAME_{ENTER,EXIT} */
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
            ir_alloc_kind_t kind;
            uint32_t scope_id;
        } map_new;             /* IR_MAP_NEW */
        struct {
            ir_val_t map;
            ir_val_t key;
            ir_val_t val;
            type_id_t key_type;
            type_id_t val_type;
        } map_op;              /* IR_MAP_{PUT,GET,REMOVE,HAS,LEN,SEED,HASH_KEY,BUCKET_INDEX,KEYS,VALUES,ENTRIES} */
        struct {
            uint32_t part_start;
            uint32_t part_count;
            ir_alloc_kind_t kind;
            uint32_t scope_id;
        } str_build;           /* IR_STR_BUILD */
        struct {
            ir_val_t str;
            ir_val_t start;
            ir_val_t end;
        } str_slice;           /* IR_STR_SLICE */
        struct {
            ir_val_t a;
            ir_val_t b; /* IR_VAL_NONE for IR_STR_CASE */
            ir_alloc_kind_t kind;
            uint32_t scope_id;
            uint8_t subop; /* IR_STR_CASE: 0 = lower, 1 = upper */
        } str_alloc;           /* IR_STR_CASE, IR_STR_REPEAT, IR_STR_JOIN */
        struct {
            ir_slot_id_t slot;
            ir_val_t val; /* IR_STORE_SLOT only */
        } slot_op;
        struct {
            shape_id_t shape;
            uint32_t arg_start;
            uint32_t arg_count;
        } struct_init; /* also IR_TUPLE_INIT (shape unused) */
        struct {
            ir_val_t base;
            shape_id_t shape;
            uint32_t field_index;
        } field_get; /* also IR_TUPLE_GET (shape unused) */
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
            ir_val_t env; /* IR_VAL_NONE, or closure value providing env for direct capturing call */
        } call;
        struct {
            instance_id_t target; /* specialized fn instance for IR_CONST_FN */
        } fn_ref;
        struct {
            instance_id_t target;
            uint32_t arg_start;
            uint32_t arg_count;
            ir_alloc_kind_t kind;
            uint32_t scope_id;
        } closure_new;         /* IR_CLOSURE_NEW */
        struct {
            ir_val_t callee;
            uint32_t arg_start;
            uint32_t arg_count;
        } call_indirect;       /* IR_CALL_INDIRECT */
        struct {
            instance_id_t target;
            uint32_t arg_start;
            uint32_t arg_count;
        } spawn;               /* IR_SPAWN */
        struct {
            ir_val_t operand;
            uint32_t variant_idx;
        } union_op;            /* IR_UNION_WRAP, IR_UNION_UNWRAP */
        struct {
            ir_val_t operand;  /* bool */
            uint32_t clause;   /* index in ir_module_t.clauses */
        } check;               /* IR_CHECK */
        struct {
            uint32_t id;       /* row in the table of types/rtcall.h */
            uint32_t nargs;
            ir_val_t args[RTCALL_MAX_ARGS];
        } rtcall;              /* IR_RTCALL */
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
    bool err_exit;           /* IR_TERM_RET in <main>: exit status 1 from `!` */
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

#endif
