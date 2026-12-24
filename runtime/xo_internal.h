/*
 * runtime/xo_internal.h - Private helpers shared across runtime modules.
 */

#ifndef XO_RUNTIME_INTERNAL_H
#define XO_RUNTIME_INTERNAL_H

#include <stddef.h>
#include <stdint.h>

#include "xo_rt.h"

[[noreturn]] void xo_rt_fatal(const char *msg);
[[noreturn]] void xo_rt_mem_exceeded(size_t used, size_t requested, size_t limit);
size_t xo_normalize_align(uint64_t align);
uintptr_t xo_align_up(uintptr_t val, size_t align);
size_t xo_mul_size(size_t a, size_t b);

void xo_rt_mem_reserve(size_t bytes);
void xo_rt_mem_release(size_t bytes);
void xo_rt_mem_resize(size_t old_bytes, size_t new_bytes);
/* Memory of which the caller keeps the size; null when there is none. */
void *xo_heap_alloc(size_t size);
void xo_heap_free(void *at, size_t size);
void *xo_heap_resize(void *at, size_t old_size, size_t size);
/* A thread that ends leaves its free memory to the others. */
void xo_heap_leave(void);

void *xo_rc_resize(void *payload, size_t size);

/* Lets threads count memory in slabs of their own, or no longer. A thread that
 * ends calls this too, to give back what it has not used. */
void xo_rt_mem_share(bool on);

/* Where this task's output goes: stdout, or what xo_io_hold() opened. The other
 * sets that, null for stdout, and returns what it was. */
typedef struct xo_held_t xo_held_t;
FILE *xo_out(void);
xo_held_t *xo_out_switch(xo_held_t *held);

/* Pure parsing/clamping helpers exposed for unit testing. */
bool xo_rt_parse_meminfo_total(const char *text, uint64_t *out_bytes);
bool xo_rt_parse_cgroup_max(const char *text, bool *out_unlimited, uint64_t *out_bytes);
bool xo_rt_parse_cgroup_v2_path(const char *text, char *out_path, size_t out_cap);
size_t xo_rt_clamp_default_mem_limit(uint64_t avail_bytes);

/* Invokes the thread-local stop hook if shutdown has been requested. */
void xo_rt_check_stop(void);

/* Per-worker alternate signal stack and TLS stack-bounds registration. */
void *xo_rt_worker_stack_guard_init(void);
void xo_rt_worker_stack_guard_destroy(void *alt_mem);

#endif
