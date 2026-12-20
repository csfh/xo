/*
 * runtime/xo_internal.h - Private helpers shared across runtime modules.
 */

#ifndef XO_RUNTIME_INTERNAL_H
#define XO_RUNTIME_INTERNAL_H

#include <stddef.h>
#include <stdint.h>

#include "xo_rt.h"

[[noreturn]] void xo_rt_fatal(const char *msg);
size_t xo_normalize_align(uint64_t align);
uintptr_t xo_align_up(uintptr_t val, size_t align);
size_t xo_mul_size(size_t a, size_t b);

#endif
