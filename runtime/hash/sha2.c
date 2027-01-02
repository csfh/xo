/*
 * runtime/hash/sha2.c - SHA-256 and SHA-512 (FIPS 180-4).
 */

#include "hash/hash.h"

#include <string.h>

#if defined(__x86_64__)
#include <immintrin.h>
#endif

/* ---- SHA-256 ---- */

static const uint32_t START_256[8] = {
    0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19,
};

static const uint32_t K_256[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

static inline uint32_t load32(const uint8_t *p) {
    uint32_t v;
    memcpy(&v, p, sizeof v);
    return __builtin_bswap32(v);
}

static inline uint64_t load64(const uint8_t *p) {
    uint64_t v;
    memcpy(&v, p, sizeof v);
    return __builtin_bswap64(v);
}

static inline uint32_t turn32(uint32_t x, unsigned n) {
    return x >> n | x << (32 - n);
}

static inline uint64_t turn64(uint64_t x, unsigned n) {
    return x >> n | x << (64 - n);
}

static void blocks_256(uint32_t state[8], const uint8_t *data, size_t count) {
    for (; count > 0; count--, data += SHA256_BLOCK) {
        uint32_t w[64];
        for (size_t i = 0; i < 16; i++) {
            w[i] = load32(data + 4 * i);
        }
        for (size_t i = 16; i < 64; i++) {
            uint32_t s0 = turn32(w[i - 15], 7) ^ turn32(w[i - 15], 18) ^ w[i - 15] >> 3;
            uint32_t s1 = turn32(w[i - 2], 17) ^ turn32(w[i - 2], 19) ^ w[i - 2] >> 10;
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t s[8];
        memcpy(s, state, sizeof s);
        for (size_t i = 0; i < 64; i++) {
            uint32_t e = s[4];
            uint32_t a = s[0];
            uint32_t t1 = s[7] + (turn32(e, 6) ^ turn32(e, 11) ^ turn32(e, 25)) +
                          ((e & s[5]) ^ (~e & s[6])) + K_256[i] + w[i];
            uint32_t t2 = (turn32(a, 2) ^ turn32(a, 13) ^ turn32(a, 22)) +
                          ((a & s[1]) ^ (a & s[2]) ^ (s[1] & s[2]));
            memmove(s + 1, s, 7 * sizeof s[0]);
            s[4] += t1;
            s[0] = t1 + t2;
        }
        for (size_t i = 0; i < 8; i++) {
            state[i] += s[i];
        }
    }
}

#if defined(__x86_64__)
/* The same with the instructions that many processors have for it. They want the state as
 * ABEF and CDGH, and do two rounds at a time. */
__attribute__((target("sha,sse4.1"))) static void blocks_256_fast(uint32_t state[8],
                                                                   const uint8_t *data,
                                                                   size_t count) {
    const __m128i order = _mm_set_epi64x(0x0c0d0e0f08090a0b, 0x0405060700010203);
    __m128i dcba = _mm_loadu_si128((const __m128i *)&state[0]);
    __m128i hgfe = _mm_loadu_si128((const __m128i *)&state[4]);
    __m128i cdab = _mm_shuffle_epi32(dcba, 0xB1);
    __m128i efgh = _mm_shuffle_epi32(hgfe, 0x1B);
    __m128i abef = _mm_alignr_epi8(cdab, efgh, 8);
    __m128i cdgh = _mm_blend_epi16(efgh, cdab, 0xF0);
    for (; count > 0; count--, data += SHA256_BLOCK) {
        __m128i abef_before = abef;
        __m128i cdgh_before = cdgh;
        __m128i w[4];
        for (size_t i = 0; i < 4; i++) {
            w[i] = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i *)(data + 16 * i)), order);
        }
#pragma GCC unroll 16
        for (size_t i = 0; i < 16; i++) {
            __m128i now = w[i % 4];
            if (i >= 4) {
                __m128i last = w[(i + 3) % 4];
                now = _mm_sha256msg1_epu32(now, w[(i + 1) % 4]);
                now = _mm_add_epi32(now, _mm_alignr_epi8(last, w[(i + 2) % 4], 4));
                now = _mm_sha256msg2_epu32(now, last);
                w[i % 4] = now;
            }
            __m128i k = _mm_add_epi32(now, _mm_loadu_si128((const __m128i *)&K_256[4 * i]));
            cdgh = _mm_sha256rnds2_epu32(cdgh, abef, k);
            abef = _mm_sha256rnds2_epu32(abef, cdgh, _mm_shuffle_epi32(k, 0x0E));
        }
        abef = _mm_add_epi32(abef, abef_before);
        cdgh = _mm_add_epi32(cdgh, cdgh_before);
    }
    __m128i feba = _mm_shuffle_epi32(abef, 0x1B);
    __m128i dchg = _mm_shuffle_epi32(cdgh, 0xB1);
    _mm_storeu_si128((__m128i *)&state[0], _mm_blend_epi16(feba, dchg, 0xF0));
    _mm_storeu_si128((__m128i *)&state[4], _mm_alignr_epi8(dchg, feba, 8));
}
#endif

static void take_blocks(uint32_t state[8], const uint8_t *data, size_t count) {
#if defined(__x86_64__)
    if (__builtin_cpu_supports("sha") && __builtin_cpu_supports("sse4.1")) {
        blocks_256_fast(state, data, count);
        return;
    }
#endif
    blocks_256(state, data, count);
}

void sha256_start(sha256_t *h) {
    memcpy(h->state, START_256, sizeof h->state);
    h->total = 0;
}

void sha256_add(sha256_t *h, const void *data, size_t len) {
    const uint8_t *from = data;
    size_t have = h->total % SHA256_BLOCK;
    h->total += len;
    if (have > 0) {
        size_t n = len < SHA256_BLOCK - have ? len : SHA256_BLOCK - have;
        memcpy(h->block + have, from, n);
        if (have + n < SHA256_BLOCK) {
            return;
        }
        take_blocks(h->state, h->block, 1);
        from += n;
        len -= n;
    }
    take_blocks(h->state, from, len / SHA256_BLOCK);
    if (len % SHA256_BLOCK > 0) {
        memcpy(h->block, from + len / SHA256_BLOCK * SHA256_BLOCK, len % SHA256_BLOCK);
    }
}

void sha256_end(sha256_t *h, uint8_t out[SHA256_SIZE]) {
    uint64_t bits = __builtin_bswap64(h->total * 8);
    uint8_t end[2 * SHA256_BLOCK] = {0x80};
    size_t have = h->total % SHA256_BLOCK;
    size_t len = (have < 56 ? 56 : 120) - have;
    memcpy(end + len, &bits, sizeof bits);
    sha256_add(h, end, len + sizeof bits);
    for (size_t i = 0; i < 8; i++) {
        uint32_t v = __builtin_bswap32(h->state[i]);
        memcpy(out + 4 * i, &v, sizeof v);
    }
}

/* ---- SHA-512 ---- */

static constexpr size_t SHA512_BLOCK = 128;

static const uint64_t START_512[8] = {
    0x6a09e667f3bcc908, 0xbb67ae8584caa73b, 0x3c6ef372fe94f82b, 0xa54ff53a5f1d36f1,
    0x510e527fade682d1, 0x9b05688c2b3e6c1f, 0x1f83d9abfb41bd6b, 0x5be0cd19137e2179,
};

/* With 16 more that nothing depends on, as blocks_512_by() reads over the end. */
static const uint64_t K_512[96] = {
    0x428a2f98d728ae22, 0x7137449123ef65cd, 0xb5c0fbcfec4d3b2f, 0xe9b5dba58189dbbc,
    0x3956c25bf348b538, 0x59f111f1b605d019, 0x923f82a4af194f9b, 0xab1c5ed5da6d8118,
    0xd807aa98a3030242, 0x12835b0145706fbe, 0x243185be4ee4b28c, 0x550c7dc3d5ffb4e2,
    0x72be5d74f27b896f, 0x80deb1fe3b1696b1, 0x9bdc06a725c71235, 0xc19bf174cf692694,
    0xe49b69c19ef14ad2, 0xefbe4786384f25e3, 0x0fc19dc68b8cd5b5, 0x240ca1cc77ac9c65,
    0x2de92c6f592b0275, 0x4a7484aa6ea6e483, 0x5cb0a9dcbd41fbd4, 0x76f988da831153b5,
    0x983e5152ee66dfab, 0xa831c66d2db43210, 0xb00327c898fb213f, 0xbf597fc7beef0ee4,
    0xc6e00bf33da88fc2, 0xd5a79147930aa725, 0x06ca6351e003826f, 0x142929670a0e6e70,
    0x27b70a8546d22ffc, 0x2e1b21385c26c926, 0x4d2c6dfc5ac42aed, 0x53380d139d95b3df,
    0x650a73548baf63de, 0x766a0abb3c77b2a8, 0x81c2c92e47edaee6, 0x92722c851482353b,
    0xa2bfe8a14cf10364, 0xa81a664bbc423001, 0xc24b8b70d0f89791, 0xc76c51a30654be30,
    0xd192e819d6ef5218, 0xd69906245565a910, 0xf40e35855771202a, 0x106aa07032bbd1b8,
    0x19a4c116b8d2d0c8, 0x1e376c085141ab53, 0x2748774cdf8eeb99, 0x34b0bcb5e19b48a8,
    0x391c0cb3c5c95a63, 0x4ed8aa4ae3418acb, 0x5b9cca4f7763e373, 0x682e6ff3d6b2b8a3,
    0x748f82ee5defb2fc, 0x78a5636f43172f60, 0x84c87814a1f0ab72, 0x8cc702081a6439ec,
    0x90befffa23631e28, 0xa4506cebde82bde9, 0xbef9a3f7b2c67915, 0xc67178f2e372532b,
    0xca273eceea26619c, 0xd186b8c721c0c207, 0xeada7dd6cde0eb1e, 0xf57d4f7fee6ed178,
    0x06f067aa72176fba, 0x0a637dc5a2c898a6, 0x113f9804bef90dae, 0x1b710b35131c471b,
    0x28db77f523047d84, 0x32caab7b40c72493, 0x3c9ebe0a15c9bebc, 0x431d67c49c100d4c,
    0x4cc5d4becb3e42b6, 0x597f299cfc657e2a, 0x5fcb6fab3ad6faec, 0x6c44198c4a475817,
};

/* Keeps the compiler from adding in another order. */
#define ADD_FIRST(sum) __asm__("" : "+r"(sum))

/* One round, which leaves the eight values where they are: the next round is called with each
 * moved on by one instead. `d` is the `e` of the next round, and what everything waits for. So
 * the part of it that takes longest is added last. `changed` is `b ^ c`, and `a ^ b` after it. */
__attribute__((always_inline)) static inline void
round_512(uint64_t a, uint64_t b, uint64_t *d, uint64_t e, uint64_t f, uint64_t g, uint64_t *h,
          uint64_t k_and_w, uint64_t *changed) {
    uint64_t known = *h + k_and_w;
    ADD_FIRST(known);
    uint64_t next = *d + known;
    ADD_FIRST(next);
    uint64_t choice = (e & f) + (~e & g);
    ADD_FIRST(choice);
    next += choice;
    ADD_FIRST(next);
    uint64_t slow = turn64(e, 14) ^ turn64(e, 18) ^ turn64(e, 41);
    ADD_FIRST(slow);
    *d = next + slow;
    uint64_t both = a ^ b;
    uint64_t most = b ^ (both & *changed);
    *changed = both;
    known += choice;
    ADD_FIRST(known);
    known += slow;
    ADD_FIRST(known);
    uint64_t turned = turn64(a, 28) ^ turn64(a, 34) ^ turn64(a, 39);
    ADD_FIRST(turned);
    most += turned;
    ADD_FIRST(most);
    *h = known + most;
}

/* Round `j` of 16, or of 8, with the values where they are then. */
#define ROUND_512(s, j, k_and_w, changed)                                                         \
    round_512((s)[(16 - (j)) % 8], (s)[(17 - (j)) % 8], &(s)[(19 - (j)) % 8],                      \
              (s)[(20 - (j)) % 8], (s)[(21 - (j)) % 8], (s)[(22 - (j)) % 8],                       \
              &(s)[(23 - (j)) % 8], (k_and_w), (changed))

__attribute__((always_inline)) static inline void
some_blocks_512(uint64_t state[8], const uint8_t *data, size_t count) {
    for (; count > 0; count--, data += SHA512_BLOCK) {
        uint64_t w[16];
        for (size_t i = 0; i < 16; i++) {
            w[i] = load64(data + 8 * i);
        }
        uint64_t s[8];
        memcpy(s, state, sizeof s);
        uint64_t changed = s[1] ^ s[2];
        for (size_t i = 0; i < 80; i += 16) {
#pragma GCC unroll 16
            for (size_t j = 0; j < 16; j++) {
                if (i > 0) {
                    uint64_t x = w[(j + 1) % 16];
                    uint64_t y = w[(j + 14) % 16];
                    w[j] += (turn64(x, 1) ^ turn64(x, 8) ^ x >> 7) + w[(j + 9) % 16] +
                            (turn64(y, 19) ^ turn64(y, 61) ^ y >> 6);
                }
                ROUND_512(s, j, K_512[i + j] + w[j], &changed);
            }
        }
        for (size_t i = 0; i < 8; i++) {
            state[i] += s[i];
        }
    }
}

#if defined(__x86_64__)
/*
 * What the rounds of a block add does not depend on the blocks before it. So it is worked out
 * for many blocks at a time, one in each lane of the vector registers: 8 with AVX-512, and 4
 * with AVX2. That is done for the next group of blocks while the rounds of this one run, as
 * they need none of these registers.
 *
 * The rounds are in assembly since the order of the instructions decides how fast they are, and
 * the compiler picks a slower one. This order is the fastest of some thousands that were
 * measured. `o` is `b ^ c`, and `n` gets `a ^ b` for the next round. The loop is 8 rounds and
 * not all 80, which would not fit into the processor's cache for decoded instructions.
 */
#define ROUND(a, b, c, d, e, f, g, h, o, n, j)                                                    \
    "rorx r12, " e ", 18\n"                                                                       \
    "mov r13, " f "\n"                                                                            \
    "and r13, " e "\n"                                                                            \
    "add " h ", [rsi + " #j " * 8 * " LANES "]\n"                                                 \
    "add " d ", " h "\n"                                                                          \
    "mov " n ", " a "\n"                                                                          \
    "xor " n ", " b "\n"                                                                          \
    "rorx r14, " e ", 41\n"                                                                       \
    "andn r15, " e ", " g "\n"                                                                    \
    "xor r14, r12\n"                                                                              \
    "rorx r12, " e ", 14\n"                                                                       \
    "add r15, r13\n"                                                                              \
    "xor r14, r12\n"                                                                              \
    "add " d ", r15\n"                                                                            \
    "add " d ", r14\n"                                                                            \
    "add " h ", r15\n"                                                                            \
    "rorx r13, " a ", 39\n"                                                                       \
    "rorx r12, " a ", 34\n"                                                                       \
    "and " o ", " n "\n"                                                                          \
    "rorx r15, " a ", 28\n"                                                                       \
    "add " h ", r14\n"                                                                            \
    "xor " o ", " b "\n"                                                                          \
    "add " h ", " o "\n"                                                                          \
    "xor r13, r12\n"                                                                              \
    "xor r13, r15\n"                                                                              \
    "add " h ", r13\n"

/* Every 8 rounds the values are in the same registers again. */
#define ROUNDS_0_TO_3                                                                             \
    ROUND("rax", "rbx", "rcx", "rdx", "r8", "r9", "r10", "r11", "rdi", "rbp", 0)                  \
    ROUND("r11", "rax", "rbx", "rcx", "rdx", "r8", "r9", "r10", "rbp", "rdi", 1)                  \
    ROUND("r10", "r11", "rax", "rbx", "rcx", "rdx", "r8", "r9", "rdi", "rbp", 2)                  \
    ROUND("r9", "r10", "r11", "rax", "rbx", "rcx", "rdx", "r8", "rbp", "rdi", 3)
#define ROUNDS_4_TO_7                                                                             \
    ROUND("r8", "r9", "r10", "r11", "rax", "rbx", "rcx", "rdx", "rdi", "rbp", 4)                  \
    ROUND("rdx", "r8", "r9", "r10", "r11", "rax", "rbx", "rcx", "rbp", "rdi", 5)                  \
    ROUND("rcx", "rdx", "r8", "r9", "r10", "r11", "rax", "rbx", "rdi", "rbp", 6)                  \
    ROUND("rbx", "rcx", "rdx", "r8", "r9", "r10", "r11", "rax", "rbp", "rdi", 7)

/* The next word of each block in the next group. r12 is where it goes, and r13 its constant. */
#define PREPARE_8                                                                                 \
    "mov r12, [rsp]\n"                                                                            \
    "mov r13, [rsp + 8]\n"                                                                        \
    "vmovdqa64 zmm0, [r12 - 15 * 64]\n"                                                           \
    "vmovdqa64 zmm1, [r12 - 2 * 64]\n"                                                            \
    "vprorq zmm2, zmm0, 1\n"                                                                      \
    "vprorq zmm3, zmm0, 8\n"                                                                      \
    "vpsrlq zmm0, zmm0, 7\n"                                                                      \
    "vpternlogq zmm0, zmm2, zmm3, 0x96\n"                                                         \
    "vprorq zmm2, zmm1, 19\n"                                                                     \
    "vprorq zmm3, zmm1, 61\n"                                                                     \
    "vpsrlq zmm1, zmm1, 6\n"                                                                      \
    "vpternlogq zmm1, zmm2, zmm3, 0x96\n"                                                         \
    "vpaddq zmm0, zmm0, [r12 - 16 * 64]\n"                                                        \
    "vpaddq zmm1, zmm1, [r12 - 7 * 64]\n"                                                         \
    "vpaddq zmm0, zmm0, zmm1\n"                                                                   \
    "vmovdqa64 [r12], zmm0\n"                                                                     \
    "vpaddq zmm0, zmm0, qword ptr [r13]{1to8}\n"                                                  \
    "vmovdqa64 [r12 + 96 * 64], zmm0\n"                                                           \
    "add qword ptr [rsp], 8 * " LANES "\n add qword ptr [rsp + 8], 8\n"

/* x ^ y ^ z, with all three turned or moved: AVX2 has no instruction for that. */
#define SIGMA_4(to, from, by1, by2, by3)                                                          \
    "vpsrlq " to ", " from ", " #by3 "\n"                                                         \
    "vpsrlq ymm2, " from ", " #by1 "\n"                                                           \
    "vpsllq ymm3, " from ", 64 - " #by1 "\n"                                                      \
    "vpxor " to ", " to ", ymm2\n"                                                                \
    "vpsrlq ymm2, " from ", " #by2 "\n"                                                           \
    "vpxor " to ", " to ", ymm3\n"                                                                \
    "vpsllq ymm3, " from ", 64 - " #by2 "\n"                                                      \
    "vpxor " to ", " to ", ymm2\n"                                                                \
    "vpxor " to ", " to ", ymm3\n"
#define PREPARE_4                                                                                 \
    "mov r12, [rsp]\n"                                                                            \
    "mov r13, [rsp + 8]\n"                                                                        \
    "vmovdqa ymm4, [r12 - 15 * 32]\n"                                                             \
    "vmovdqa ymm5, [r12 - 2 * 32]\n"                                                              \
    SIGMA_4("ymm0", "ymm4", 1, 8, 7)                                                              \
    SIGMA_4("ymm1", "ymm5", 19, 61, 6)                                                            \
    "vpaddq ymm0, ymm0, [r12 - 16 * 32]\n"                                                        \
    "vpaddq ymm1, ymm1, [r12 - 7 * 32]\n"                                                         \
    "vpaddq ymm0, ymm0, ymm1\n"                                                                   \
    "vmovdqa [r12], ymm0\n"                                                                       \
    "vpbroadcastq ymm1, [r13]\n"                                                                  \
    "vpaddq ymm0, ymm0, ymm1\n"                                                                   \
    "vmovdqa [r12 + 96 * 32], ymm0\n"                                                             \
    "add qword ptr [rsp], 8 * " LANES "\n add qword ptr [rsp + 8], 8\n"

/* On the stack are `next`, `k`, `state`, `blocks`, and where `added` ends for this block. */
#define FUNCTION_START                                                                            \
    ".intel_syntax noprefix\n"                                                                    \
    "push rbx\n push rbp\n push r12\n push r13\n push r14\n push r15\n"                           \
    "lea rax, [rsi + 80 * 8 * " LANES "]\n"                                                       \
    "push rax\n push r8\n push rdi\n push rcx\n push rdx\n"                                       \
    "mov rax, [rdi]\n mov rbx, [rdi + 8]\n mov rcx, [rdi + 16]\n mov rdx, [rdi + 24]\n"           \
    "mov r8, [rdi + 32]\n mov r9, [rdi + 40]\n mov r10, [rdi + 48]\n mov r11, [rdi + 56]\n"       \
    "1: mov rdi, rbx\n xor rdi, rcx\n"                                                            \
    ".p2align 6\n"                                                                                \
    "2:\n"
#define FUNCTION_END                                                                              \
    "add rsi, 8 * 8 * " LANES "\n"                                                                \
    "cmp rsi, [rsp + 32]\n"                                                                       \
    "jne 2b\n"                                                                                    \
    "mov r12, [rsp + 16]\n"                                                                       \
    "add rax, [r12]\n add rbx, [r12 + 8]\n add rcx, [r12 + 16]\n add rdx, [r12 + 24]\n"           \
    "add r8, [r12 + 32]\n add r9, [r12 + 40]\n add r10, [r12 + 48]\n add r11, [r12 + 56]\n"       \
    "mov [r12], rax\n mov [r12 + 8], rbx\n mov [r12 + 16], rcx\n mov [r12 + 24], rdx\n"           \
    "mov [r12 + 32], r8\n mov [r12 + 40], r9\n mov [r12 + 48], r10\n mov [r12 + 56], r11\n"       \
    "sub rsi, 80 * 8 * " LANES " - 8\n"                                                           \
    "add qword ptr [rsp + 32], 8\n"                                                               \
    "dec qword ptr [rsp + 24]\n"                                                                  \
    "jnz 1b\n"                                                                                    \
    "add rsp, 40\n"                                                                               \
    "pop r15\n pop r14\n pop r13\n pop r12\n pop rbp\n pop rbx\n"                                 \
    "vzeroupper\n ret\n"                                                                          \
    ".att_syntax prefix\n"

/* The rounds of the first `blocks` lanes. `added` is what they add, and `next` where the next
 * words of the next group go, with the constants from `k` on. */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Woverlength-strings"
#define LANES "8"
[[gnu::naked]] static void rounds_by_8([[maybe_unused]] uint64_t state[8],
                                       [[maybe_unused]] const uint64_t *added,
                                       [[maybe_unused]] uint64_t *next,
                                       [[maybe_unused]] const uint64_t *k,
                                       [[maybe_unused]] size_t blocks) {
    __asm__(FUNCTION_START PREPARE_8 ROUNDS_0_TO_3 ROUNDS_4_TO_7 FUNCTION_END);
}
#undef LANES
#define LANES "4"
[[gnu::naked]] static void rounds_by_4([[maybe_unused]] uint64_t state[8],
                                       [[maybe_unused]] const uint64_t *added,
                                       [[maybe_unused]] uint64_t *next,
                                       [[maybe_unused]] const uint64_t *k,
                                       [[maybe_unused]] size_t blocks) {
    __asm__(FUNCTION_START PREPARE_4 ROUNDS_0_TO_3 PREPARE_4 ROUNDS_4_TO_7 FUNCTION_END);
}
#undef LANES
#pragma GCC diagnostic pop

/* The words of a group of blocks, and then the same with the constants added. The last 16 of
 * each are not used: as many are worked out as fit in with the rounds. */
static constexpr size_t MAX_LANES = 8;
typedef struct group_t {
    alignas(64) uint64_t words[2 * 96 * MAX_LANES];
} group_t;

/* Words `i` to `i + 3` of four blocks, which are the rows, as four rows of a word each. */
__attribute__((target("avx2"), always_inline)) static inline void
read_four(__m256i rows[4], const uint8_t *data, size_t i) {
    const __m256i order = _mm256_setr_epi8(7, 6, 5, 4, 3, 2, 1, 0, 15, 14, 13, 12, 11, 10, 9, 8, 7,
                                           6, 5, 4, 3, 2, 1, 0, 15, 14, 13, 12, 11, 10, 9, 8);
#pragma GCC unroll 4
    for (size_t j = 0; j < 4; j++) {
        const uint8_t *from = data + SHA512_BLOCK * j + 8 * i;
        rows[j] = _mm256_shuffle_epi8(_mm256_loadu_si256((const __m256i *)from), order);
    }
    __m256i even_low = _mm256_unpacklo_epi64(rows[0], rows[1]);
    __m256i odd_low = _mm256_unpackhi_epi64(rows[0], rows[1]);
    __m256i even_high = _mm256_unpacklo_epi64(rows[2], rows[3]);
    __m256i odd_high = _mm256_unpackhi_epi64(rows[2], rows[3]);
    rows[0] = _mm256_permute2x128_si256(even_low, even_high, 0x20);
    rows[1] = _mm256_permute2x128_si256(odd_low, odd_high, 0x20);
    rows[2] = _mm256_permute2x128_si256(even_low, even_high, 0x31);
    rows[3] = _mm256_permute2x128_si256(odd_low, odd_high, 0x31);
}

/* Each row is written as it is read later, as the processor has to wait for it otherwise. */
__attribute__((target("avx2"))) static void read_by_4(group_t *group, const uint8_t *data) {
#pragma GCC unroll 4
    for (size_t i = 0; i < 16; i += 4) {
        __m256i rows[4];
        read_four(rows, data, i);
#pragma GCC unroll 4
        for (size_t j = 0; j < 4; j++) {
            __m256i *to = (__m256i *)group->words + i + j;
            __m256i k = _mm256_set1_epi64x((long long)K_512[i + j]);
            _mm256_store_si256(to, rows[j]);
            _mm256_store_si256(to + 96, _mm256_add_epi64(rows[j], k));
        }
    }
}

__attribute__((target("arch=x86-64-v4"))) static void read_by_8(group_t *group,
                                                                const uint8_t *data) {
#pragma GCC unroll 4
    for (size_t i = 0; i < 16; i += 4) {
        __m256i low[4];
        __m256i high[4];
        read_four(low, data, i);
        read_four(high, data + 4 * SHA512_BLOCK, i);
#pragma GCC unroll 4
        for (size_t j = 0; j < 4; j++) {
            __m512i *to = (__m512i *)group->words + i + j;
            __m512i row = _mm512_inserti64x4(_mm512_castsi256_si512(low[j]), high[j], 1);
            __m512i k = _mm512_set1_epi64((long long)K_512[i + j]);
            _mm512_store_si512(to, row);
            _mm512_store_si512(to + 96, _mm512_add_epi64(row, k));
        }
    }
}

/* Works out all that is left of a group at once, for the first one. The last 16 words stay in
 * registers, as each is needed again two steps later. */
#define PREPARE_GROUP(lanes)                                                                      \
    typedef uint64_t lanes_t __attribute__((vector_size(8 * (lanes))));                           \
    lanes_t *words = (lanes_t *)group->words;                                                     \
    lanes_t w[16];                                                                                \
    memcpy(w, words, sizeof w);                                                                   \
    for (size_t i = 16; i < 80; i += 16) {                                                        \
        _Pragma("GCC unroll 16") for (size_t j = 0; j < 16; j++) {                                \
            lanes_t x = w[(j + 1) % 16];                                                          \
            lanes_t y = w[(j + 14) % 16];                                                         \
            w[j] += w[(j + 9) % 16] + ((x >> 1 | x << 63) ^ (x >> 8 | x << 56) ^ x >> 7);         \
            w[j] += (y >> 19 | y << 45) ^ (y >> 61 | y << 3) ^ y >> 6;                            \
            words[i + j] = w[j];                                                                  \
            words[i + j + 96] = w[j] + K_512[i + j];                                              \
        }                                                                                         \
    }

__attribute__((target("avx2"))) static void prepare_by_4(group_t *group) {
    PREPARE_GROUP(4)
}

__attribute__((target("arch=x86-64-v4"))) static void prepare_by_8(group_t *group) {
    PREPARE_GROUP(8)
}

typedef void read_fn_t(group_t *group, const uint8_t *data);
typedef void prepare_fn_t(group_t *group);
typedef void rounds_fn_t(uint64_t state[8], const uint64_t *added, uint64_t *next,
                         const uint64_t *k, size_t blocks);

__attribute__((target("avx2"), always_inline)) static inline void
blocks_512_by(size_t lanes, read_fn_t *read, prepare_fn_t *prepare, rounds_fn_t *rounds,
              uint64_t state[8], const uint8_t *data, size_t count) {
    group_t groups[2];
    uint8_t padded[MAX_LANES * SHA512_BLOCK];
    size_t now = 0;
    if (count < lanes) {
        memset(padded, 0, sizeof padded);
        memcpy(padded, data, count * SHA512_BLOCK);
    }
    read(&groups[0], count < lanes ? padded : data);
    prepare(&groups[0]);
    while (count > 0) {
        size_t here = count < lanes ? count : lanes;
        data += here * SHA512_BLOCK;
        count -= here;
        group_t *next = &groups[now ^ 1];
        if (count >= lanes) {
            read(next, data);
        } else if (count > 0) {
            memset(padded, 0, sizeof padded);
            memcpy(padded, data, count * SHA512_BLOCK);
            read(next, padded);
        }
        rounds(state, groups[now].words + 96 * lanes, next->words + 16 * lanes, &K_512[16], here);
        now ^= 1;
    }
}

__attribute__((target("bmi2"))) static void blocks_512_bmi2(uint64_t state[8],
                                                            const uint8_t *data, size_t count) {
    some_blocks_512(state, data, count);
}

__attribute__((target("avx2,bmi2"))) static void blocks_512_avx2(uint64_t state[8],
                                                                 const uint8_t *data,
                                                                 size_t count) {
    blocks_512_by(4, read_by_4, prepare_by_4, rounds_by_4, state, data, count);
}

__attribute__((target("arch=x86-64-v4"))) static void blocks_512_avx512(uint64_t state[8],
                                                                        const uint8_t *data,
                                                                        size_t count) {
    blocks_512_by(8, read_by_8, prepare_by_8, rounds_by_8, state, data, count);
}
#endif

static void blocks_512(uint64_t state[8], const uint8_t *data, size_t count) {
#if defined(__x86_64__)
    /* For only a few blocks, a group is not worth it. */
    bool avx512 = __builtin_cpu_supports("x86-64-v4");
    if (avx512 && count >= 2) {
        blocks_512_avx512(state, data, count);
        return;
    }
    if (avx512 || (__builtin_cpu_supports("avx2") && __builtin_cpu_supports("bmi2"))) {
        if (count >= 4) {
            blocks_512_avx2(state, data, count);
        } else {
            blocks_512_bmi2(state, data, count);
        }
        return;
    }
#endif
    some_blocks_512(state, data, count);
}

void sha512(const void *data, size_t len, uint8_t out[SHA512_SIZE]) {
    uint64_t state[8];
    memcpy(state, START_512, sizeof state);
    blocks_512(state, data, len / SHA512_BLOCK);
    size_t rest = len % SHA512_BLOCK;
    uint8_t end[2 * SHA512_BLOCK] = {0};
    if (rest > 0) {
        memcpy(end, (const uint8_t *)data + len - rest, rest);
    }
    end[rest] = 0x80;
    size_t size = rest < 112 ? SHA512_BLOCK : 2 * SHA512_BLOCK;
    uint64_t bits = __builtin_bswap64((uint64_t)len * 8); /* the upper half is 0 */
    memcpy(end + size - sizeof bits, &bits, sizeof bits);
    blocks_512(state, end, size / SHA512_BLOCK);
    for (size_t i = 0; i < 8; i++) {
        uint64_t v = __builtin_bswap64(state[i]);
        memcpy(out + 8 * i, &v, sizeof v);
    }
}
