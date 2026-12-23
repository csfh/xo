/*
 * smt/internal.h - Shared state of the SMT encoder.
 *
 * A function is encoded by walking its blocks in reverse postorder with its
 * back edges cut (encode.c). Each instruction defines constants of the
 * script (inst.c, calls.c), each block a path condition, and the frame
 * slots and list heap are merged where paths join. Clause predicates and
 * the callees evaluated in place are walked the same way, in other modes.
 */

#ifndef XO_SMT_INTERNAL_H
#define XO_SMT_INTERNAL_H

#include "base/map.h"
#include "base/str.h"
#include "smt/smt.h"

/* ---- Text in an arena ---- */

typedef struct smt_sb_t {
    arena_t *arena;
    char *data;  /* NUL-terminated once anything was added */
    size_t len;
    size_t cap;
    bool oom;
} smt_sb_t;

void smt_sb_addn(smt_sb_t *sb, const char *s, size_t n);
void smt_sb_add(smt_sb_t *sb, const char *s);
[[gnu::format(printf, 2, 3)]] void smt_sb_printf(smt_sb_t *sb, const char *fmt, ...);
/* The formatted text; "" (with `arena` exhausted) on failure. */
[[gnu::format(printf, 2, 3)]] const char *smt_fmt(arena_t *arena, const char *fmt, ...);

/* ---- What a function does besides returning (effects.c) ---- */

static constexpr uint32_t SMT_MAX_PATH = 4;

/* Where a list reference comes from. */
typedef enum : uint8_t {
    SMT_ORG_NONE,  /* nothing stored yet */
    SMT_ORG_LOCAL, /* a list this code allocated */
    SMT_ORG_ROOT,  /* a parameter or slot, then fields */
    SMT_ORG_ANY,
} smt_origin_kind_t;

typedef struct smt_origin_t {
    smt_origin_kind_t kind;
    uint32_t root;
    uint32_t path_len;
    uint32_t path[SMT_MAX_PATH];
} smt_origin_t;

/* A list or map a function may change. */
typedef struct smt_write_t {
    type_id_t elem; /* list element type, or map type when `is_map` */
    bool is_map;
    bool len;  /* a push or map put/remove: the length changes too */
    bool any;  /* which container is not known */
    uint32_t param;
    uint32_t path_len;
    uint32_t path[SMT_MAX_PATH];
} smt_write_t;

typedef array_t(smt_write_t) smt_write_array_t;

typedef struct smt_fx_t {
    smt_write_array_t writes;
    smt_write_array_t spawn_writes; /* writes of tasks that may outlive this function */
    bool reads_heap;
    bool reads_len;
    bool reads_data;
    bool returns_only_spawn; /* returns the handle of its sole escaping spawn */
    bool nondet;   /* two calls with equal arguments may differ */
    bool indirect; /* calls a function value: anything may change */
    bool recursive;
} smt_fx_t;

struct smt_program_t {
    arena_t *arena;
    const ir_module_t *mod;
    const char *(*source_line)(void *ctx, node_id_t node);
    void *source_ctx;

    smt_fx_t *fx;          /* per function */
    bool *is_invariant;    /* per function: a shape invariant's method */
    const char **shapes;   /* per shape: its symbol, unique */

    /* The element type of every list type: the parts of the list heap. */
    type_id_t *lists;
    uint32_t nlists;

    /* Every map(K, V) type: the parts of the map heap. */
    type_id_t *maps;
    uint32_t nmaps;

    bool oom;
};

/*
 * The origin of value `v` of `fn`: `defs` maps a value to its instruction,
 * `slots` gives each slot's origin.
 */
smt_origin_t smt_origin(const ir_fn_t *fn, const uint32_t *defs, const smt_origin_t *slots,
                        ir_val_t v);
smt_origin_t smt_origin_join(smt_origin_t a, smt_origin_t b);
/* Value -> index of the instruction that defines it, or NULL on OOM. */
uint32_t *smt_defs(arena_t *arena, const ir_fn_t *fn);
/* Adds `w` unless present; false on OOM. */
bool smt_add_write(arena_t *arena, smt_write_array_t *writes, smt_write_t w);
/* Adds what instruction `in` of `fn` may change, seen through `slots`. */
bool smt_inst_writes(smt_program_t *prog, const ir_fn_t *fn, const uint32_t *defs,
                     const smt_origin_t *slots, const ir_inst_t *in, smt_write_array_t *out);
bool smt_map_writes_through_args(arena_t *arena, const ir_fn_t *fn, const uint32_t *defs,
                                 const smt_origin_t *slots, uint32_t arg_start,
                                 uint32_t arg_count, const smt_write_array_t *src,
                                 smt_write_array_t *out);
uint32_t *smt_block_frame_depths(arena_t *arena, const ir_fn_t *fn);
uint32_t smt_single_def_slot(const ir_fn_t *fn, uint32_t start_block, uint32_t start_inst,
                             ir_val_t val);
bool smt_val_is_handle(const ir_fn_t *fn, const uint32_t *defs, ir_val_t hv, ir_val_t spawn_val,
                       uint32_t h_slot);
bool smt_spawn_escapes(arena_t *arena, const ir_fn_t *fn, const uint32_t *defs,
                       const uint64_t *loop_body, uint32_t loop_header, uint32_t start_block,
                       uint32_t start_inst);
bool smt_analyze_effects(smt_program_t *prog);
/*
 * True when the value that instruction `made` of `fn` produces has only been
 * in variables (or projections) of `fn` whenever instruction `call` runs: no
 * list or closure inside it was given to a call or put in another value, so
 * `call` cannot return a list from it. False when not clear, or on OOM.
 */
bool smt_is_private(arena_t *arena, const ir_module_t *mod, const ir_fn_t *fn, uint32_t made,
                    uint32_t call);
/*
 * True when every parameter of `fn` that may hold `list_type` (or a function
 * value) has stayed in variables or projections of `fn` whenever `call` runs.
 */
bool smt_params_private(arena_t *arena, const ir_module_t *mod, const ir_fn_t *fn,
                        type_id_t list_type, uint32_t call);
/* True when values of `type` hold a list, directly or inside. */
bool smt_type_has_list(const ir_module_t *mod, type_id_t type);
/* True when values of `type` hold a map, directly or inside. */
bool smt_type_has_map(const ir_module_t *mod, type_id_t type);
/* True when values of `type` hold a list or map, directly or inside. */
bool smt_type_has_heap(const ir_module_t *mod, type_id_t type);
/* True when values of `type` hold `list_type` (or `map_type`), directly or inside. */
bool smt_type_has_list_of(const ir_module_t *mod, type_id_t type, type_id_t list_type);
/* True when values of `type` hold a function or closure, directly or inside. */
bool smt_type_has_fn(const ir_module_t *mod, type_id_t type);
/* True when comparing values of `type` may compare floats. */
bool smt_type_has_float(const ir_module_t *mod, type_id_t type);
/* The index in prog->lists of list element type `elem`, or UINT32_MAX. */
uint32_t smt_list_index(const smt_program_t *prog, type_id_t elem);
/* The index in prog->maps of map type `map_type`, or UINT32_MAX. */
uint32_t smt_map_index(const smt_program_t *prog, type_id_t map_type);

/* ---- One script ---- */

/* A value: its term, and why a counterexample using it may not be real. */
typedef struct smt_sym_t {
    const char *term;  /* NULL: never set */
    const char *doubt; /* NULL: exactly modeled */
} smt_sym_t;

/*
 * A list of the heap whose content is in doubt, and so is that of any list
 * that may be the same one; `ref` NULL is every list.
 */
typedef struct smt_taint_t {
    const char *ref;
    const char *why;
    const struct smt_taint_t *next;
} smt_taint_t;

/*
 * A live concurrent task that may write `ref` (`NULL` = any list in this
 * heap partition) at any interleaving point until joined or its frame exits.
 */
typedef struct smt_writer_t {
    uint32_t task_idx;       /* index in e->tasks, or UINT32_MAX for an opaque/list-owned writer */
    uint32_t frame_uid;      /* owning join frame uid, or UINT32_MAX if unowned */
    uint32_t owner_list_idx; /* list partition index of `owner_list`, or UINT32_MAX */
    const char *owner_list;  /* SMT list ref whose elements hold all tasks of this writer, or NULL */
    const char *ref;
    const char *active; /* Bool SMT term: writer is live when this holds ("true" if always) */
    const char *why;
    const struct smt_writer_t *next;
} smt_writer_t;

/* Per-path active join-block frame stack (mirrors runtime `tls_top_frame`). */
typedef struct smt_jframe_t {
    uint32_t scope_id;
    uint32_t uid;
    const struct smt_jframe_t *prev;
} smt_jframe_t;

typedef struct smt_arr_t {
    const char *term;  /* NULL: as on entry */
    const smt_taint_t *taint;
    const smt_writer_t *writers;
} smt_arr_t;

/* The frame slots and the list/map heap at a point. */
typedef struct smt_state_t {
    smt_sym_t *slots;
    uint32_t nslots;
    smt_arr_t *len;  /* per prog->lists */
    smt_arr_t *data;
    smt_arr_t *mlen; /* per prog->maps */
    smt_arr_t *mhas;
    smt_arr_t *mval;
    const smt_jframe_t *join_frames;
    /*
     * Why a counterexample on a path to here may not be real: something
     * assumed on it was not modeled exactly, so the assumption says less
     * than the program knows. NULL: nothing was.
     */
    const char *doubt;
} smt_state_t;

/* How a walk treats what can trap or be checked. */
typedef enum : uint8_t {
    SMT_WALK_CHECK,  /* the function being verified: prove it */
    SMT_WALK_OBLIGE, /* code run as part of it (invariants): prove safety */
    SMT_WALK_ASSUME, /* a callee, proven on its own: assume it did not trap */
    SMT_WALK_PURE,   /* a clause or a fact: define terms, assert nothing */
} smt_mode_t;

struct smt_frame_t;

/* A list source of the function being verified that unrelated calls cannot return. */
typedef enum : uint8_t {
    SMT_OWN_ALLOC, /* a list IR_LIST_NEW made in this frame */
    SMT_OWN_PARAM, /* an entry parameter (or unmodified entry list element) */
    SMT_OWN_CALL,  /* the fresh return value of an earlier IR_CALL */
} smt_own_kind_t;

typedef struct smt_own_t {
    smt_own_kind_t kind;
    uint32_t inst;
    const char *term;
    type_id_t type;
} smt_own_t;

typedef array_t(smt_own_t) smt_own_array_t;

/* One spawned task tracked within a function's SMT encoding. */
typedef struct smt_task_rec_t {
    const char *handle_term;     /* unique integer constant standing for this handle */
    uint32_t target_id;          /* `ir_fn_t` id of the task body or call wrapper */
    uint32_t frame_id;           /* owning join frame id, or UINT32_MAX */
    smt_sym_t *caps;             /* captured values at spawn time */
    uint32_t ncaps;
    smt_sym_t outcome;           /* symbolic outcome from walking the task body */
    const char *invalidated_why; /* non-NULL if a concurrent write invalidated `outcome` */
    bool has_outcome;
    bool joined;
    bool is_symbolic; /* true when `handle_term` is a symbolic Int (e.g. loop slot or helper) */
} smt_task_rec_t;

typedef array_t(smt_task_rec_t) smt_task_array_t;

typedef struct smt_enc_t {
    smt_program_t *prog;
    arena_t *arena;
    smt_sb_t prelude;
    smt_sb_t body;
    smt_script_t *script;

    const char **sorts; /* per type id: its sort, once declared */
    const char **len0;  /* per prog->lists: the heap on entry, once used */
    const char **data0;
    const char **mlen0; /* per prog->maps: the map heap on entry, once used */
    const char **mhas0;
    const char **mval0;
    map_t ufuns;        /* declared uninterpreted functions */
    map_t entries;      /* terms naming values from before the function ran */

    uint32_t next;   /* fresh names */
    uint32_t depth;  /* nesting of walks */
    uint32_t allocs; /* lists allocated: the n-th is the reference -n */
    uint32_t task_ids;
    uint32_t frame_uids;
    smt_task_array_t tasks;

    /* Of those, the ones the function itself makes; and see `apart` of an
     * obligation, here of one at this point. */
    smt_own_array_t own;
    const char *apart;

    /* The frame being verified, for counterexample values. */
    const struct smt_frame_t *top;
} smt_enc_t;

typedef struct smt_frame_t {
    smt_enc_t *e;
    const ir_fn_t *fn;
    smt_mode_t mode;
    smt_sym_t *vals;
    smt_state_t st;
    const char *pc;
    const char *pc_doubt;

    /* The block and instruction being executed, and each loop's blocks (`words` per loop). */
    uint32_t block;
    uint32_t cur_inst;
    const uint64_t *bodies;
    uint32_t words;
} smt_frame_t;

/* True when the frame's block is inside loop `loop` of its function. */
bool smt_in_loop(const smt_frame_t *f, uint32_t loop);

/* ---- sorts.c ---- */

/* The sort of `type`, declaring what it needs. */
const char *smt_sort(smt_enc_t *e, type_id_t type);
/* The accessor, constructor and tester names of a datatype. */
const char *smt_field_name(smt_enc_t *e, shape_id_t sid, uint32_t field);
const char *smt_shape_cons(smt_enc_t *e, shape_id_t sid);
const char *smt_tuple_cons(smt_enc_t *e, type_id_t tuple_ty);
const char *smt_tuple_field(smt_enc_t *e, type_id_t tuple_ty, uint32_t idx);
const char *smt_variant_cons(smt_enc_t *e, type_id_t sum, uint32_t variant);
const char *smt_variant_field(smt_enc_t *e, type_id_t sum, uint32_t variant);
/* The heap on entry. */
const char *smt_len0(smt_enc_t *e, uint32_t list);
const char *smt_data0(smt_enc_t *e, uint32_t list);
const char *smt_mlen0(smt_enc_t *e, uint32_t map_idx);
const char *smt_mhas0(smt_enc_t *e, uint32_t map_idx);
const char *smt_mval0(smt_enc_t *e, uint32_t map_idx);
const char *smt_int_literal(smt_enc_t *e, type_id_t type, uint64_t bits);
const char *smt_str_literal(smt_enc_t *e, const char *s, size_t len);
/* The bounds of integer type `type`, and its width. */
void smt_int_bounds(type_id_t type, const char **lo, const char **hi, const char **span);

/* ---- encode.c ---- */

const char *smt_fresh(smt_enc_t *e, const char *prefix);
/* A new constant of `type`, unconstrained. */
const char *smt_declare(smt_enc_t *e, type_id_t type);
/* A new name for `expr`. */
const char *smt_define(smt_enc_t *e, const char *sort, const char *expr);
/* Asserts `fact` where `pc` holds. */
void smt_assume(smt_enc_t *e, const char *pc, const char *fact);
const char *smt_and(smt_enc_t *e, const char *a, const char *b);
/* What must hold at this point: an obligation, then assumed. */
void smt_oblige(smt_frame_t *f, smt_site_kind_t site_kind, uint32_t clause, const char *what,
                const char *broken, const char *note, const char *goal, const char *doubt,
                const char *unsupported);
/* The obligation that contract `clause` holds here. */
void smt_oblige_clause(smt_frame_t *f, smt_site_kind_t site_kind, uint32_t clause,
                       const char *note, const char *goal, const char *doubt);

/* A state with `nslots` unset slots and the heap on entry. */
bool smt_state_init(smt_enc_t *e, smt_state_t *st, uint32_t nslots);
bool smt_state_copy(smt_enc_t *e, smt_state_t *dst, const smt_state_t *src, uint32_t nslots);
/*
 * `src` with every doubt dropped. A clause evaluated in it is in doubt only
 * if its own expression is not modeled, which is when assuming it loses
 * something: what its inputs are in doubt of stays with them.
 */
bool smt_state_clean(smt_enc_t *e, smt_state_t *dst, const smt_state_t *src);
/* True when list `term` names one that existed before the function ran. */
bool smt_is_entry(const smt_enc_t *e, const char *term);
/* False only when list references `a` and `b` cannot be the same list. */
bool smt_may_alias(const smt_enc_t *e, const char *a, const char *b);
/* The current term of a heap array. */
const char *smt_len_term(smt_enc_t *e, const smt_state_t *st, uint32_t list);
const char *smt_data_term(smt_enc_t *e, const smt_state_t *st, uint32_t list);
const char *smt_mlen_term(smt_enc_t *e, const smt_state_t *st, uint32_t map_idx);
const char *smt_mhas_term(smt_enc_t *e, const smt_state_t *st, uint32_t map_idx);
const char *smt_mval_term(smt_enc_t *e, const smt_state_t *st, uint32_t map_idx);
/* Why the content of list `ref` is in doubt, or NULL. */
const char *smt_taint_of(const smt_enc_t *e, const smt_arr_t *arr, const char *ref);
void smt_taint(smt_enc_t *e, smt_arr_t *arr, const char *ref, const char *why);
/* Active concurrent writers on a heap array. */
const char *smt_live_writer_cond(smt_enc_t *e, const smt_arr_t *arr, const char *ref,
                                 const char **out_why);
void smt_add_writer(smt_enc_t *e, smt_arr_t *arr, uint32_t task_idx, uint32_t frame_uid,
                    const char *ref, const char *active, const char *why);
void smt_add_writer_owned(smt_enc_t *e, smt_arr_t *arr, uint32_t task_idx, uint32_t frame_uid,
                          uint32_t owner_list_idx, const char *owner_list, const char *ref,
                          const char *active, const char *why);
void smt_remove_task_writers(smt_enc_t *e, smt_state_t *st, uint32_t task_idx);
void smt_remove_frame_writers(smt_enc_t *e, smt_state_t *st, uint32_t frame_uid);
void smt_narrow_joined_writers(smt_frame_t *f, const char *hterm, uint32_t skip_task);
void smt_detach_owner_list(smt_enc_t *e, smt_state_t *st, uint32_t list_idx, const char *ref);
void smt_forget_arr_ref(smt_frame_t *f, uint32_t list, bool is_len, const char *ref,
                        const char *why);
void smt_forget_arr_ref_if(smt_frame_t *f, uint32_t list, bool is_len, const char *ref,
                           const char *cond, const char *why);
void smt_forget_map_ref(smt_frame_t *f, uint32_t map_idx, const char *ref, const char *why);
void smt_forget_map_ref_if(smt_frame_t *f, uint32_t map_idx, const char *ref,
                           const char *cond, const char *why);

typedef struct smt_returned_t {
    smt_sym_t ret;     /* term NULL for unit */
    smt_state_t state; /* the heap on return */
    bool returns;      /* false when no path returns */
} smt_returned_t;

/*
 * Walks `fn` from `entry` under `pc`. False when the function cannot be
 * encoded (and `out` is unset).
 */
bool smt_walk(smt_enc_t *e, const ir_fn_t *fn, smt_mode_t mode, const smt_state_t *entry,
              const char *pc, const char *pc_doubt, smt_returned_t *out);

/* ---- inst.c ---- */

void smt_exec(smt_frame_t *f, const ir_inst_t *in);
/* The "file:line" of an instruction. */
const char *smt_line(const smt_enc_t *e, node_id_t node);

/* ---- calls.c ---- */

enum : uint32_t {
    SMT_FACT_PARAM = 1u << 0,      /* list references are from before this frame */
    SMT_FACT_INVARIANTS = 1u << 1, /* shape invariants that read no list */
    SMT_FACT_ALL_INVARIANTS = 1u << 2,
};

/*
 * Asserts, where `guard` holds, what every value of `type` satisfies: the
 * range of an integer, the bounds of a list's length and which list it can
 * be, and the invariants of a shape the flags ask for. Returns why an
 * assumed invariant was not modeled exactly, or NULL.
 */
const char *smt_facts(smt_enc_t *e, const smt_state_t *st, const char *term, type_id_t type,
               uint32_t flags, const char *guard);
void smt_call(smt_frame_t *f, const ir_inst_t *in);
void smt_spawn(smt_frame_t *f, const ir_inst_t *in);
void smt_join(smt_frame_t *f, const ir_inst_t *in);
void smt_join_frame_enter(smt_frame_t *f, const ir_inst_t *in);
void smt_join_frame_exit(smt_frame_t *f, const ir_inst_t *in);
void smt_invalidate_tasks(smt_frame_t *f, uint32_t list, const char *ref, const char *why);
void smt_invalidate_map_tasks(smt_frame_t *f, uint32_t map_idx, const char *ref,
                              const char *why);
/*
 * The value of clause `id`'s predicate with its slots taken from `st`, its
 * params from `args` (NULL: from `st` too) and `.` from `result`.
 */
smt_sym_t smt_eval_clause(smt_enc_t *e, uint32_t id, const smt_state_t *st,
                          const smt_sym_t *args, const smt_sym_t *result);

#endif
