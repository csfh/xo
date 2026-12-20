/*
 * runtime/xo_list.c - Heap list creation, growth, and plain drop helper.
 */

#include "xo_internal.h"

#include <stdlib.h>
#include <string.h>

static void *xo_aligned_malloc(size_t bytes, size_t align) {
    if (align <= alignof(max_align_t)) {
        return malloc(bytes);
    }
    size_t rounded = xo_align_up(bytes, align);
    return aligned_alloc(align, rounded);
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
        void *data = xo_aligned_malloc(bytes, a);
        if (data == nullptr) {
            xo_rt_fatal("out of memory allocating list buffer");
        }
        list->data = data;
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
    void *new_data = nullptr;
    if (a > alignof(max_align_t)) {
        new_data = xo_aligned_malloc(new_bytes, a);
        if (new_data != nullptr && old_bytes > 0 && list->data != nullptr) {
            memcpy(new_data, list->data, old_bytes);
        }
        free(list->data);
    } else {
        new_data = realloc(list->data, new_bytes);
    }
    if (new_data == nullptr) {
        xo_rt_fatal("out of memory growing list buffer");
    }
    list->data = new_data;
    list->cap = new_cap;
}

void xo_list_drop_plain(void *payload) {
    if (payload == nullptr) {
        return;
    }
    xo_list_t *list = payload;
    free(list->data);
    list->data = nullptr;
}

void xo_list_free_data(void *data) {
    free(data);
}

