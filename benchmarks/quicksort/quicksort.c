#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

static void swap(int64_t *xs, int64_t i, int64_t j) {
    int64_t tmp = xs[i];
    xs[i] = xs[j];
    xs[j] = tmp;
}

static int64_t partition(int64_t *xs, int64_t lo, int64_t hi) {
    int64_t pivot = xs[hi];
    int64_t i = lo;
    for (int64_t j = lo; j < hi; j++) {
        if (xs[j] <= pivot) {
            swap(xs, i, j);
            i++;
        }
    }
    swap(xs, i, hi);
    return i;
}

static void qsort_lomuto(int64_t *xs, int64_t lo, int64_t hi) {
    if (lo < hi) {
        int64_t p = partition(xs, lo, hi);
        qsort_lomuto(xs, lo, p - 1);
        qsort_lomuto(xs, p + 1, hi);
    }
}

static bool is_sorted(const int64_t *xs, int64_t len) {
    if (len < 2) {
        return true;
    }
    for (int64_t i = 0; i < len - 1; i++) {
        if (xs[i] > xs[i + 1]) {
            return false;
        }
    }
    return true;
}

int main(void) {
    const int64_t n = 200000;
    int64_t *data = malloc((size_t)n * sizeof(int64_t));
    if (data == NULL) {
        fprintf(stderr, "out of memory\n");
        return 1;
    }

    int64_t state = 1;
    for (int64_t i = 0; i < n; i++) {
        state = (state * 48271) % 2147483647;
        data[i] = state;
    }

    qsort_lomuto(data, 0, n - 1);

    const char *sorted_str = is_sorted(data, n) ? "true" : "false";
    printf("quicksort(%" PRId64 "): sorted=%s first=%" PRId64 " mid=%" PRId64 " last=%" PRId64 "\n",
           n, sorted_str, data[0], data[n / 2], data[n - 1]);
    free(data);
    return 0;
}
