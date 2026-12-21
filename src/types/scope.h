/*
 * types/scope.h - Lexical scopes, the symbol table, and the resolve pass
 * that runs before type checking.
 *
 * Overview
 * --------
 * resolve_file() walks the whole tree once, in source order, with a stack
 * of lexical scopes. It binds every identifier use to the symbol it names,
 * gives every binding a local slot in its function's frame, and reports
 * every rule that does not depend on types:
 *
 *   - undefined names, use before definition, and redeclaration (nothing
 *     may be shadowed; see below);
 *   - captures: nested functions and lambdas capture outer `$`, `~`, and
 *     parameter bindings by value (with flat transitive captures threaded
 *     through enclosing functions); assigning to a captured binding is an
 *     error; top-level `$` functions and `#` constants stay direct;
 *   - bindings without an initializer;
 *   - assignment to a `$` or `#` binding;
 *   - `#` constants: a SCREAMING_SNAKE_CASE name and a value known at
 *     compile time (literals, `|` / `_`, other `#` constants, function
 *     literals, and operators, casts, and parentheses over them);
 *   - break / continue outside a loop, and a `:` else that does not follow
 *     a `?` or a conditional `:`;
 *   - code that can never run (see "Reachability" below);
 *   - a match without arms, and a `!` error return outside a function;
 *   - a width-tagged literal after a unary `-` or `!` (`-<i32> 32`: the
 *     sign belongs after the tag, `<i32> -32`); a cast is an expression
 *     like any other, so `-<i32> (x)` is fine;
 *   - unknown width tags and out-of-range numeric literals, except an
 *     untagged integer that fits ui64: whether it fits depends on the
 *     integer type it adopts, so the checker reports it (see "Literals" in
 *     types/check.h);
 *   - every construct the checker does not support yet.
 *
 * Resolution does not depend on argument types, so it is done once per
 * function rather than once per specialization, and each of these
 * diagnostics is reported once even when a function is specialized several
 * times or never called. The one exception is an untagged integer literal
 * too big for i64: the checker reports it, where the type it adopts is
 * known, so not in a function nobody calls. The checker (types/check.h)
 * then only computes types. An unsupported node is reported here and
 * never entered; the checker gives it TYPE_ERROR without a second message.
 *
 * Reachability
 * ------------
 * A statement that cannot complete ends the code of its block that can
 * run: a `^`, a `!` in a function, a `<` or a `>` in a loop (elsewhere
 * those two and a top-level `!` are errors of their own, and leave
 * nothing); an if / else chain that ends in an
 * unconditional `:` and none of whose blocks can reach its end; a match
 * with a `:` arm (or both `|` and `_` arms) none of whose arms can; and a
 * loop with neither a condition nor a `<` that can run. Everything after it
 * in the block is unreachable code, reported once, at its first statement
 * ("nothing after the '^' on line 2 can run"). Conditions are not
 * evaluated: `? _ { ... }` may run as far as this is concerned. A call is
 * not a jump either, even to a function that never returns. Unreachable
 * code is still resolved, so a function bound there can be called, but it
 * reports nothing more, adds nothing to its function's returns, and is
 * flagged RESOLVE_F_UNREACHABLE for the checker, which does not check it;
 * the body of a function literal in it is resolved as usual. A construct
 * the checker does not support counts as one that can complete.
 *
 * Returns
 * -------
 * `^ value` returns from the function (a bare `^` returns unit); at the
 * top level it is the script's result. `! value` is an error return, not
 * supported yet, and an error outside a function. A bare `^`
 * in a function that also has a `^ value` is "none", and so is reaching
 * the end of its body: either makes the function option-shaped, also not
 * supported yet (fn_info_t.return_unsupported). It is reported once, at
 * the first bare `^`, else at the function, and not for an end that can
 * be reached when a `!` already makes the function result-shaped.
 * Whether a `^` has a value is read from the source, not from its type:
 * `^ f()` has one even when `f` returns unit. The script follows the same
 * rules, as the function the file's top level is.
 */

#ifndef XO_TYPES_SCOPE_H
#define XO_TYPES_SCOPE_H

#include <stdint.h>

/*
 * Declarations live in `src/types/scope/{shape,fn}.h`.
 */

#include "types/scope/shape.h"
#include "types/scope/fn.h"

#endif
