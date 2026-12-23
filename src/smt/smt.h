/*
 * smt/smt.h - Verification of xo contracts with an SMT solver.
 *
 * Each function instance of a lowered module (before region inference)
 * becomes one SMT-LIB2 script: its definitions and assumptions in program
 * order, and the obligations to prove at points within it. An obligation
 * holds when the solver finds no execution that reaches it and breaks it.
 *
 * What is modeled, per function:
 *   - integers as `Int` with their type's range, wrapping as they do at run
 *     time; `bool` as `Bool`; `str` as `String`;
 *   - shapes, results and unions as datatypes;
 *   - lists as references into a heap of lengths and elements;
 *   - calls by the callee's contracts alone (a callee without contracts and
 *     loops is evaluated in place instead);
 *   - loops by their invariants: the values a loop changes are arbitrary at
 *     the start of an iteration, but for what the invariants say.
 *
 * What the model does not know (floats, function values, the clock, what
 * an unspecified callee returns or a loop leaves behind) is unconstrained,
 * and marked: a counterexample that depends on it is reported as `unknown`
 * instead of as a bug. Proofs are of partial correctness.
 */

#ifndef XO_SMT_SMT_H
#define XO_SMT_SMT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "base/arena.h"
#include "base/array.h"
#include "ir/ir.h"

/* Bumped when the meaning of a cached `ok` changes. */
static constexpr uint32_t XO_SMT_ENCODER_VERSION = 1;

/* How a value of the model prints in a counterexample. */
typedef enum : uint8_t {
    SMT_SHOW_INT,
    SMT_SHOW_BOOL,
    SMT_SHOW_STR,
    SMT_SHOW_LEN,  /* a list length */
} smt_show_t;

/* One value a counterexample reports: `label` in the source, `term` in the script. */
typedef struct smt_watch_t {
    const char *label;
    const char *term;
    smt_show_t show;

    /*
     * For element `index` of a list: the watch of its length, shown only
     * when that is greater. UINT32_MAX for other values.
     */
    uint32_t len_at;
    uint32_t index;
} smt_watch_t;

typedef array_t(smt_watch_t) smt_watch_array_t;

/* Which runtime trap or contract check an obligation stands for. */
typedef enum : uint8_t {
    SMT_SITE_NONE,
    SMT_SITE_DIV_ZERO,
    SMT_SITE_DIV_OVERFLOW,
    SMT_SITE_BOUNDS,
    SMT_SITE_CHECK,
    SMT_SITE_PRECOND,
    SMT_SITE_ARG_INV,
} smt_site_kind_t;

typedef struct smt_site_t {
    smt_site_kind_t kind;
    uint32_t top_inst;
    uint32_t fn_id;
    uint32_t inst;
    uint32_t clause;
} smt_site_t;

typedef struct smt_obligation_t {
    /* What must hold: "file:line: <what>: <clause>". */
    const char *what;

    /* The same, said of one that does not: "... <what> failed: ...". */
    const char *broken;

    /* Where it must hold ("called at line 8"), or NULL. */
    const char *note;

    /* The bytes of the script body in scope. */
    size_t pos;

    /* The path condition, and what must hold there. */
    const char *pc;
    const char *goal;

    /* Why a counterexample may not be real, or NULL. */
    const char *doubt;

    /*
     * What to add when asking again after a counterexample: that no call
     * returned a list it could not have. One that is gone then was not real.
     * NULL: nothing to add.
     */
    const char *apart;

    /* Why it cannot be checked at all (no solver call), or NULL. */
    const char *unsupported;

    smt_site_t site;
    smt_watch_array_t watch;
} smt_obligation_t;

typedef array_t(smt_obligation_t) smt_obligation_array_t;

/* One function's script. */
typedef struct smt_script_t {
    uint32_t fn_id;

    /* Datatype, heap and function declarations. */
    const char *prelude;
    size_t prelude_len;

    /* Definitions and assumptions, in program order. */
    const char *body;
    size_t body_len;

    /* Entry constant and heap names for counterexample execution. */
    const char **params;
    const char **captures;
    const char **len0;
    const char **data0;
    const char **mlen0;
    const char **mhas0;
    const char **mval0;
    const char **sorts;

    smt_obligation_array_t obligations;

    bool oom;
} smt_script_t;

/* What the encoder needs of a whole program. */
typedef struct smt_program_t smt_program_t;

/*
 * Analyzes `mod` for encoding. `source_line` maps an AST node to "file:line"
 * (never NULL) with `ctx`. NULL on allocation failure.
 */
smt_program_t *smt_program_new(arena_t *arena, const ir_module_t *mod,
                               const char *(*source_line)(void *ctx, node_id_t node),
                               void *ctx);

/* Encodes function `fn` of the program. NULL on allocation failure. */
smt_script_t *smt_encode_function(smt_program_t *prog, uint32_t fn);

/*
 * The script that asks for one obligation, from `(reset)` on: the prelude,
 * the body it can see, its watches and its negation, then `(get-model)`.
 * `apart` adds what the obligation's `apart` says. Returns the text,
 * NUL-terminated, and its length in `*len`; NULL on allocation failure.
 */
const char *smt_obligation_script(arena_t *arena, const smt_script_t *script, size_t index,
                                  bool apart, size_t *len);

/* The whole of `script`, each obligation between `push` and `pop`. */
const char *smt_full_script(arena_t *arena, const smt_script_t *script, size_t *len);

/* ---- The solver ---- */

/* A running z3, which answers one question after another. */
typedef struct smt_solver_t {
    const char *path;
    const char *version;
    uint32_t timeout_ms; /* per question */

    pid_t pid; /* 0: not running */
    int in;
    int out;
    uint32_t asked;
    char *answer; /* to the last question */
} smt_solver_t;

typedef enum : uint8_t {
    SMT_UNSAT,   /* proven */
    SMT_SAT,     /* a counterexample */
    SMT_UNKNOWN, /* the solver gave up */
    SMT_TIMEOUT,
    SMT_FAILED,  /* the solver could not run or answered nothing */
} smt_verdict_t;

/*
 * Starts the z3 in $PATH, giving it `timeout_ms` for each question. Returns
 * false, with a message in `*error`, when that fails.
 */
bool smt_solver_start(arena_t *arena, uint32_t timeout_ms, smt_solver_t *z3,
                      const char **error);
void smt_solver_stop(smt_solver_t *z3);

/*
 * Asks `script` (`len` bytes, from smt_obligation_script). `*output` is what
 * z3 printed after its verdict, valid until the next question.
 */
smt_verdict_t smt_solve(smt_solver_t *z3, const char *script, size_t len,
                        const char **output);

/*
 * The value of constant `name` in a `(get-model)` answer, as its source text
 * in `arena`; NULL when the model does not give it.
 */
const char *smt_model_value(arena_t *arena, const char *model, const char *name);

/*
 * Evaluates `expr` in `z3`'s active model (after an `SMT_SAT` answer and
 * before the next question's `(reset)`), returning the trimmed answer text in
 * `arena`, or NULL when `z3` cannot evaluate it.
 */
const char *smt_eval(arena_t *arena, smt_solver_t *z3, const char *expr);

/* What happens when a function is run on a counterexample's entry values. */
typedef enum : uint8_t {
    SMT_RUN_FAILED,       /* broke the obligation under test */
    SMT_RUN_PASSED,       /* returned cleanly, or stopped before reaching it */
    SMT_RUN_INCONCLUSIVE, /* hit a step/size bound, clock, or missing model */
} smt_run_t;

/*
 * Extracts entry values for `script->fn_id` from `z3`'s active model and runs
 * the function in a bounded, side-effect-free IR interpreter to check whether
 * obligation `index` actually fails. When `model` is non-NULL and the runner
 * refines under-constrained list lengths, `*model` is updated in `model_arena`.
 */
smt_run_t smt_run_counterexample(arena_t *arena, const smt_program_t *prog,
                                 const smt_script_t *script, size_t index, smt_solver_t *z3,
                                 arena_t *model_arena, const char **model);

#endif
