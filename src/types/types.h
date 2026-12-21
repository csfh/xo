/*
 * types/types.h - Interned types for the check stage, and the numeric
 * literal rules every pass shares.
 *
 * Overview
 * --------
 * Every type the checker talks about is interned once in a type_table_t, so
 * two types are equal exactly when their type_id_t values are equal. The
 * table lives in an arena and has no removal: a type is valid for as long as
 * its table.
 *
 * The primitive types are interned first, in a fixed order, so their ids are
 * compile-time constants (TYPE_I64, TYPE_BOOL, ...) that need no lookup. Only
 * function types are interned on demand. A function type names the
 * AST_FUNCTION node it was written as: currently a function value is known
 * statically and is only ever called directly, so the node is the whole
 * identity of the value.
 *
 * Two ids are sentinels rather than types a program can have:
 *
 *   TYPE_ERROR    the type of something already diagnosed. Every rule that
 *                 sees it stays quiet, so one mistake gives one diagnostic.
 *   TYPE_UNKNOWN  the return type of a function whose body is still being
 *                 checked, seen through a recursive call. The checker
 *                 re-checks a body once that return type is known.
 *
 * Literals
 * --------
 * type_check_literal() decides the type of an AST_NUMBER or AST_TAGGED node
 * and whether its value fits. Both the resolve pass, which reports a bad
 * literal once, and the checker, which only needs the type, call it, so the
 *
 * Declarations live in `src/types/types/{core,literal}.h`.
 */

#ifndef XO_TYPES_TYPES_H
#define XO_TYPES_TYPES_H

#include "types/types/core.h"
#include "types/types/literal.h"

#endif
