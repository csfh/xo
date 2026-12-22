#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

typedef struct {
    int64_t *data;
    int64_t len;
    int64_t cap;
} i64_vec_t;

static void vec_push(i64_vec_t *v, int64_t value) {
    if (v->len == v->cap) {
        int64_t new_cap = v->cap == 0 ? 4 : v->cap * 2;
        int64_t *new_data = realloc(v->data, (size_t)new_cap * sizeof(int64_t));
        if (new_data == NULL) {
            fprintf(stderr, "out of memory\n");
            exit(1);
        }
        v->data = new_data;
        v->cap = new_cap;
    }
    v->data[v->len++] = value;
}

static i64_vec_t primes_up_to(int64_t limit) {
    bool *is_prime = malloc((size_t)(limit + 1) * sizeof(bool));
    if (is_prime == NULL) {
        fprintf(stderr, "out of memory\n");
        exit(1);
    }
    for (int64_t i = 0; i <= limit; i++) {
        is_prime[i] = i >= 2;
    }

    for (int64_t p = 2; p * p <= limit; p++) {
        if (is_prime[p]) {
            for (int64_t m = p * p; m <= limit; m += p) {
                is_prime[m] = false;
            }
        }
    }

    i64_vec_t primes = {0};
    for (int64_t i = 0; i <= limit; i++) {
        if (is_prime[i]) {
            vec_push(&primes, i);
        }
    }
    free(is_prime);
    return primes;
}

int main(void) {
    const int64_t limit = 5000000;
    i64_vec_t primes = primes_up_to(limit);
    int64_t total = 0;
    for (int64_t i = 0; i < primes.len; i++) {
        total += primes.data[i];
    }
    int64_t last = primes.data[primes.len - 1];
    printf("primes up to %" PRId64 ": count=%" PRId64 " sum=%" PRId64 " last=%" PRId64 "\n",
           limit, primes.len, total, last);
    free(primes.data);
    return 0;
}
