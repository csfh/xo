/*
 * types/check.h - The check stage: type inference per specialization.
 *
 * Overview
 * --------
 * check_file() runs the resolve pass (types/scope.h) and then infers the
 * type of every expression that can run. It never mutates the tree; all it
 * learns is kept in side tables keyed by node_id_t.
 *
 * The file's top-level statements are checked first, as a function
 * instance named `<main>` with no arguments (its fn_node is 0, the file
 * node). Functions are checked lazily: a call to a function with a tuple of
 * argument types it has not been called with before creates a new
 * fn_instance_t, a specialization, and checks the function's body with its
 * parameters bound to those types. One AST_FUNCTION can therefore have
 * several instances, and each has its own side tables. A function that is
 * never called is resolved but not type-checked.
 *
 * Closed functions
 * ----------------
 * A function body reads only its own frame (parameters and locals), the
 * functions it can see, and `#` constants (see "Namespaces" in
 * types/scope.c). A function's type is its literal, known before anything
 * runs, and a constant's type is computed once from its value, which
 * involves nothing but literals and other constants. So an instance's
 * types depend only on its argument types and on the return types of the
 * instances it calls, never on how far another body has been checked.
 *
 * Literals
 * --------
 * There is no implicit widening, but an untagged integer literal (`1`,
 * `-1`, `(2)`) has no width of its own beyond the i64 default: it adopts
 * the integer type its context gives it. The contexts are the other
 * operand of a binary operator (comparisons included), the matched value
 * of a match arm, the binding a `~` assigns, and the return type for a
 * `^`. Its value must fit the adopted type (`<i8> x + 200` is an error,
 * `<ui64> x + 18446744073709551615` is not). A minus directly on the
 * literal is part of its value, as in the resolve pass (`<i8> x + -128`
 * fits); one further out negates at run time, so in `<i8> x + -(128)` the
 * 128 is out of range. A float, a tagged literal, a call argument, and a
 * `$` initializer adopt nothing, and two explicit widths never mix.
 *
 * A literal never decides a type that is still unknown. Next to an operand
 * of type TYPE_UNKNOWN, a binary operator's result stays unknown, rather
 * than the literal's i64, so `^ count(n - 1) + 1` waits for count's return
 * type. A `^` of a literal leaves an unknown return type open the same
 * way, so a later `^ n` with n i32 decides it; only when every other `^`
 * had a type, or none can get one, is the return type the literal's i64.
 * Until then nothing about the literal is reported, not even a value too
 * big for i64, since the type it adopts may yet be ui64.
 *
 * Recursion
 * ---------
 * An instance is registered before its body is checked, with
 * `return_type == TYPE_UNKNOWN` and state INST_CHECKING, so a recursive
 * call finds it and sees TYPE_UNKNOWN. (One whose function the resolve
 * pass found option- or result-shaped starts with TYPE_ERROR instead: see
 * fn_info_t.return_unsupported.) The first `^` with a concrete type sets
 * the return type; every other `^` must agree. A bare `^` returns unit, in
 * a function with no `^ value`. TYPE_UNKNOWN flows through expressions
 * without diagnostics.
 *
 * After `<main>` finishes, resolve_unknown_returns() repeats a simple
 * fixpoint pass over instances that observed TYPE_UNKNOWN, callees before
 * callers, until no return type changes. If any instance is still
 * TYPE_UNKNOWN, ones with an untagged literal `^` settle to i64 and ones
 * with an already-diagnosed `^` settle to TYPE_ERROR; the loop runs again.
 * Whatever is still TYPE_UNKNOWN after that reports one "cannot infer"
 * error and gets TYPE_ERROR, followed by one final pass so callers do not
 * cascade.
 *
 * A return type that becomes TYPE_ERROR keeps the diagnostics of the check
 * that settled it (fn_instance_t.kept): a later check may see the error
 * come back through a recursive call and report nothing, which would leave
 * the error unexplained.
 *
 * Notes
 * -----
 * A type error inside a specialization points at the function's body, so
 * on its own it does not say which call gave the body the types it failed
 * with. Every instance remembers the call that created it, its first call
 * with those argument types (fn_instance_t.called_at, .caller), and each
 * diagnostic of an instance other than `<main>` gets one note per call on
 * that chain, innermost first, back to the call in the script:
 *
 *     2:5: error: mismatched operand types for '+': i64 and f64 ...
 *     5:9: note: in add(i64, f64), called here
 *
 * Calls with the same argument types share the instance, so the note names
 * the first of them. A chain longer than CHECK_MAX_NOTES shows its first
 * CHECK_MAX_NOTES - 1 calls and then the outermost one, with how many it
 * leaves out. The notes are in check_t.notes, apart from the diagnostic
 * list, which the lexer and parser share.
 *
 * Limits
 * ------
 * Specializations multiply: a function that recurses with its arguments
 * permuted can reach millions of type tuples. Checking stops creating
 * instances at CHECK_MAX_INSTANCES with one diagnostic.
 *
 * Side tables
 * -----------
 * Each instance records, for the nodes of its function:
 *   - the type of every expression it checked, and of each binding;
 *   - the target instance of every AST_CALL;
 * and exposes, through the lookup helpers below, the resolved symbol of
 * every AST_IDENT it checked and the scope / local slot of every binding.
 * Symbols and slots come from the resolve pass: they do not depend on
 *
 * Declarations live in `src/types/check/{instance,result}.h`.
 */

#ifndef XO_TYPES_CHECK_H
#define XO_TYPES_CHECK_H

#include "types/check/instance.h"
#include "types/check/result.h"

#endif
