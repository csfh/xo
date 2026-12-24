/*
 * types/rtcall.h - Table of plain `runtime.<name>(...)` calls.
 *
 * Every entry is one call from an embedded `std/` module into a C function in
 * `runtime/`, and all of them share one IR instruction (`IR_RTCALL`). Adding
 * a call takes a row here, the C function, and its address in the JIT's
 * symbol table; the checker, IR passes, and codegen read the row.
 *
 * C ABI. Arguments are passed in order: `str` as `(const char *ptr, int64_t
 * len)` and `i64` as `int64_t`. The result shape decides the rest:
 *
 *   RTCALL_UNIT      void f(args...)
 *   RTCALL_I64       int64_t f(args...)
 *   RTCALL_LIST      xo_list_t *f(args..., drop_fn)
 *   RTCALL_INTS      xo_list_t *f(args..., drop_fn)
 *   RTCALL_RES_STR   uint8_t f(args..., xo_str_t *out)
 *   RTCALL_RES_LIST  uint8_t f(args..., drop_fn, xo_list_t **out, xo_str_t *err)
 *
 * The `RES` forms return 1 with the `ok` value or 0 with an `str` error.
 * A function that returns nothing also gets `void *owner` after each `len`:
 * what it has to retain to keep the string, or null when it has to copy it.
 * Arguments are borrowed. Returned strings and lists are RC-owned by the
 * caller, or have a null owner when static.
 */

#ifndef XO_TYPES_RTCALL_H
#define XO_TYPES_RTCALL_H

#include <stdint.h>

#include "base/str.h"
#include "types/types.h"

static constexpr uint32_t RTCALL_MAX_ARGS = 6;

typedef enum : uint8_t {
    RTCALL_UNIT,     /* unit */
    RTCALL_I64,      /* i64 */
    RTCALL_LIST,     /* [str] */
    RTCALL_INTS,     /* [i64] */
    RTCALL_RES_STR,  /* result(str, str) */
    RTCALL_RES_LIST, /* result([str], str) */
} rtcall_ret_t;

typedef struct rtcall_t {
    const char *name;   /* `runtime.<name>` */
    const char *symbol; /* C function in runtime/ */
    rtcall_ret_t ret;
    uint8_t nargs;
    type_id_t args[RTCALL_MAX_ARGS]; /* TYPE_STR or TYPE_I64 */
} rtcall_t;

/* Not a valid index in the table. */
static constexpr uint32_t RTCALL_NONE = UINT32_MAX;

/* Index of `runtime.<name>`, or RTCALL_NONE. */
uint32_t rtcall_find(str_t name);

/* The row at `id`, or nullptr when out of range. */
const rtcall_t *rtcall_get(uint32_t id);

/* The xo type a call returns, or TYPE_NONE when out of memory. */
type_id_t rtcall_type(type_table_t *types, const rtcall_t *call);

/* Whether `type` is the one rtcall_type() gives, without interning anything. */
bool rtcall_returns(const type_table_t *types, const rtcall_t *call, type_id_t type);

#endif
