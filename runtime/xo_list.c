/*
 * runtime/xo_list.c - Heap list creation, growth, and plain drop helper.
 */

#include "xo_internal.h"

#include <stdlib.h>
#include <string.h>

typedef struct xo_list_buf_hdr_t {
    size_t alloc_size;
    void *raw_alloc;
} xo_list_buf_hdr_t;

static constexpr size_t LIST_HDR_SPAN =
    ((sizeof(xo_list_buf_hdr_t) + alignof(max_align_t) - 1) / alignof(max_align_t)) *
    alignof(max_align_t);

static void *list_buf_alloc(size_t bytes, size_t align) {
    if (align <= alignof(max_align_t)) {
        if (bytes > SIZE_MAX - LIST_HDR_SPAN) {
            xo_rt_fatal("allocation size overflow");
        }
        size_t total = LIST_HDR_SPAN + bytes;
        xo_rt_mem_reserve(total);
        void *raw = xo_heap_alloc(total);
        if (raw == nullptr) {
            xo_rt_mem_release(total);
            xo_rt_fatal("out of memory allocating list buffer");
        }
        uint8_t *payload = (uint8_t *)raw + LIST_HDR_SPAN;
        xo_list_buf_hdr_t *hdr = ((xo_list_buf_hdr_t *)payload) - 1;
        hdr->alloc_size = total;
        hdr->raw_alloc = raw;
        return payload;
    }

    size_t hdr_size = sizeof(xo_list_buf_hdr_t);
    if (bytes > SIZE_MAX - hdr_size || (align - 1) > SIZE_MAX - hdr_size - bytes) {
        xo_rt_fatal("allocation size overflow");
    }
    size_t total = hdr_size + (align - 1) + bytes;
    xo_rt_mem_reserve(total);
    void *raw = xo_heap_alloc(total);
    if (raw == nullptr) {
        xo_rt_mem_release(total);
        xo_rt_fatal("out of memory allocating list buffer");
    }
    uintptr_t payload = xo_align_up((uintptr_t)raw + hdr_size, align);
    xo_list_buf_hdr_t *hdr = ((xo_list_buf_hdr_t *)payload) - 1;
    hdr->alloc_size = total;
    hdr->raw_alloc = raw;
    return (void *)payload;
}

static void list_buf_free(void *data) {
    if (data == nullptr) {
        return;
    }
    xo_list_buf_hdr_t *hdr = ((xo_list_buf_hdr_t *)data) - 1;
    size_t alloc_size = hdr->alloc_size;
    void *raw = hdr->raw_alloc;
    xo_heap_free(raw, alloc_size);
    xo_rt_mem_release(alloc_size);
}

static void *list_buf_realloc(void *old_data, size_t old_copy_bytes, size_t new_bytes,
                              size_t align) {
    if (old_data == nullptr) {
        return list_buf_alloc(new_bytes, align);
    }
    if (align > alignof(max_align_t)) {
        void *new_data = list_buf_alloc(new_bytes, align);
        if (old_copy_bytes > 0) {
            memcpy(new_data, old_data, old_copy_bytes);
        }
        list_buf_free(old_data);
        return new_data;
    }
    if (new_bytes > SIZE_MAX - LIST_HDR_SPAN) {
        xo_rt_fatal("allocation size overflow");
    }
    size_t new_total = LIST_HDR_SPAN + new_bytes;
    xo_list_buf_hdr_t *old_hdr = ((xo_list_buf_hdr_t *)old_data) - 1;
    size_t old_total = old_hdr->alloc_size;
    void *old_raw = old_hdr->raw_alloc;
    xo_rt_mem_resize(old_total, new_total);
    void *new_raw = xo_heap_resize(old_raw, old_total, new_total);
    if (new_raw == nullptr) {
        xo_rt_mem_resize(new_total, old_total);
        xo_rt_fatal("out of memory growing list buffer");
    }
    uint8_t *new_data = (uint8_t *)new_raw + LIST_HDR_SPAN;
    xo_list_buf_hdr_t *new_hdr = ((xo_list_buf_hdr_t *)new_data) - 1;
    new_hdr->alloc_size = new_total;
    new_hdr->raw_alloc = new_raw;
    return new_data;
}

xo_list_t *xo_list_new_region(xo_region_t *r, int64_t cap, uint64_t elem_size,
                              uint64_t elem_align) {
    if (r == nullptr || cap < 0) {
        xo_rt_fatal("invalid arguments to xo_list_new_region");
    }
    xo_list_t *list = xo_region_alloc(r, sizeof(xo_list_t), alignof(xo_list_t));
    list->data = nullptr;
    list->len = 0;
    list->cap = 0;
    list->owner = nullptr;
    list->region = r;
    if (cap > 0 && elem_size > 0) {
        size_t bytes = xo_mul_size((size_t)cap, (size_t)elem_size);
        list->data = xo_region_alloc(r, bytes, elem_align);
        list->cap = cap;
    }
    return list;
}

xo_list_t *xo_list_new_rc(int64_t cap, uint64_t elem_size, uint64_t elem_align,
                          void (*drop_fn)(void *payload)) {
    if (cap < 0) {
        xo_rt_fatal("invalid capacity in xo_list_new_rc");
    }
    xo_list_t *list = xo_rc_alloc(sizeof(xo_list_t), alignof(xo_list_t),
                                  drop_fn != nullptr ? drop_fn : xo_list_drop_plain);
    list->data = nullptr;
    list->len = 0;
    list->cap = 0;
    list->owner = list;
    list->region = nullptr;
    if (cap > 0 && elem_size > 0) {
        size_t a = xo_normalize_align(elem_align);
        size_t bytes = xo_mul_size((size_t)cap, (size_t)elem_size);
        list->data = list_buf_alloc(bytes, a);
        list->cap = cap;
    }
    return list;
}

void xo_list_reserve(xo_list_t *list, int64_t need, uint64_t elem_size, uint64_t elem_align) {
    if (list == nullptr || need <= list->cap) {
        return;
    }
    if (elem_size == 0) {
        list->cap = need;
        return;
    }
    int64_t new_cap = list->cap > 0 ? list->cap : 4;
    while (new_cap < need) {
        if (new_cap > INT64_MAX / 2) {
            new_cap = need;
            break;
        }
        new_cap *= 2;
    }
    size_t old_bytes = list->len > 0 ? xo_mul_size((size_t)list->len, (size_t)elem_size) : 0;
    size_t new_bytes = xo_mul_size((size_t)new_cap, (size_t)elem_size);

    if (list->region != nullptr) {
        void *new_data = xo_region_alloc(list->region, new_bytes, elem_align);
        if (old_bytes > 0 && list->data != nullptr) {
            memcpy(new_data, list->data, old_bytes);
        }
        list->data = new_data;
        list->cap = new_cap;
        return;
    }

    size_t a = xo_normalize_align(elem_align);
    list->data = list_buf_realloc(list->data, old_bytes, new_bytes, a);
    list->cap = new_cap;
}

void xo_list_drop_plain(void *payload) {
    if (payload == nullptr) {
        return;
    }
    xo_list_t *list = payload;
    list_buf_free(list->data);
    list->data = nullptr;
}

void xo_list_free_data(void *data) {
    list_buf_free(data);
}
