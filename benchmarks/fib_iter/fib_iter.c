#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>

static int64_t fib_iter(int64_t n) {
    if (n < 2) {
        return n;
    }
    int64_t prev = 0;
    int64_t curr = 1;
    for (int64_t i = 2; i <= n; i++) {
        int64_t next = prev + curr;
        prev = curr;
        curr = next;
    }
    return curr;
}

int main(void) {
    const int64_t rounds = 1000000;
    const int64_t mod = 1000000007;
    int64_t acc = 0;
    for (int64_t r = 1; r <= rounds; r++) {
        int64_t n = 40 + (acc % 36);
        acc = (acc + fib_iter(n)) % mod;
    }
    printf("fib_iter(%" PRId64 ") = %" PRId64 "\n", rounds, acc);
    return 0;
}
