/*
 * test_blake3.c - Unit tests for standalone clean-room BLAKE3.
 *
 * Expected digests were cross-checked against the reference libblake3 library
 * across empty, single-block, multi-block, chunk-boundary (1024/1025), and
 * multi-chunk inputs (pattern: buf[i] = i % 251).
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "base/blake3.h"

static int failures = 0;

static void check_vector(size_t len, const char *expected_hex) {
    uint8_t *buf = nullptr;
    if (len > 0) {
        buf = malloc(len);
        if (buf == nullptr) {
            fprintf(stderr, "FAIL test_blake3: malloc(%zu) failed\n", len);
            failures++;
            return;
        }
        for (size_t i = 0; i < len; i++) {
            buf[i] = (uint8_t)(i % 251);
        }
    }

    uint8_t digest[XO_BLAKE3_OUT_LEN];
    char hex[XO_BLAKE3_OUT_LEN * 2 + 1];

    /* One-shot hash. */
    xo_blake3_hash(buf, len, digest);
    xo_blake3_hex(digest, hex);
    if (strcmp(hex, expected_hex) != 0) {
        fprintf(stderr, "FAIL len=%zu one-shot:\n  expected %s\n  got      %s\n",
                len, expected_hex, hex);
        failures++;
    }

    /* Streaming in 37-byte chunks to cross block and 1024-byte chunk edges. */
    xo_blake3_t h;
    xo_blake3_init(&h);
    for (size_t off = 0; off < len; ) {
        size_t step = len - off < 37 ? len - off : 37;
        xo_blake3_update(&h, buf + off, step);
        off += step;
    }
    xo_blake3_final(&h, digest);
    xo_blake3_hex(digest, hex);
    if (strcmp(hex, expected_hex) != 0) {
        fprintf(stderr, "FAIL len=%zu stream-37:\n  expected %s\n  got      %s\n",
                len, expected_hex, hex);
        failures++;
    }

    /* Byte-by-byte streaming for lengths up to 4096. */
    if (len <= 4096) {
        xo_blake3_init(&h);
        for (size_t i = 0; i < len; i++) {
            xo_blake3_update(&h, buf + i, 1);
        }
        xo_blake3_final(&h, digest);
        xo_blake3_hex(digest, hex);
        if (strcmp(hex, expected_hex) != 0) {
            fprintf(stderr, "FAIL len=%zu stream-1:\n  expected %s\n  got      %s\n",
                    len, expected_hex, hex);
            failures++;
        }
    }

    free(buf);
    printf("  ok   len_%zu\n", len);
}

static void check_typed_helpers(void) {
    xo_blake3_t a, b;
    uint8_t da[XO_BLAKE3_OUT_LEN], db[XO_BLAKE3_OUT_LEN];

    xo_blake3_init(&a);
    xo_blake3_u8(&a, 0x42);
    xo_blake3_u32(&a, 0x12345678u);
    xo_blake3_u64(&a, 0x0102030405060708ull);
    xo_blake3_bytes(&a, "xo", 2);
    xo_blake3_final(&a, da);

    /* Same sequence with a different byte string must differ. */
    xo_blake3_init(&b);
    xo_blake3_u8(&b, 0x42);
    xo_blake3_u32(&b, 0x12345678u);
    xo_blake3_u64(&b, 0x0102030405060708ull);
    xo_blake3_bytes(&b, "xy", 2);
    xo_blake3_final(&b, db);

    if (memcmp(da, db, XO_BLAKE3_OUT_LEN) == 0) {
        fprintf(stderr, "FAIL typed_helpers: distinct inputs collided\n");
        failures++;
        return;
    }

    /* Length-prefixing must separate ("a", "bc") from ("ab", "c"). */
    xo_blake3_init(&a);
    xo_blake3_bytes(&a, "a", 1);
    xo_blake3_bytes(&a, "bc", 2);
    xo_blake3_final(&a, da);

    xo_blake3_init(&b);
    xo_blake3_bytes(&b, "ab", 2);
    xo_blake3_bytes(&b, "c", 1);
    xo_blake3_final(&b, db);

    if (memcmp(da, db, XO_BLAKE3_OUT_LEN) == 0) {
        fprintf(stderr, "FAIL typed_helpers: bytes framing collided\n");
        failures++;
        return;
    }

    printf("  ok   typed_helpers\n");
}

int main(void) {
    check_vector(0,      "af1349b9f5f9a1a6a0404dea36dcc9499bcb25c9adc112b7cc9a93cae41f3262");
    check_vector(1,      "2d3adedff11b61f14c886e35afa036736dcd87a74d27b5c1510225d0f592e213");
    check_vector(64,     "4eed7141ea4a5cd4b788606bd23f46e212af9cacebacdc7d1f4c6dc7f2511b98");
    check_vector(65,     "de1e5fa0be70df6d2be8fffd0e99ceaa8eb6e8c93a63f2d8d1c30ecb6b263dee");
    check_vector(1024,   "42214739f095a406f3fc83deb889744ac00df831c10daa55189b5d121c855af7");
    check_vector(1025,   "d00278ae47eb27b34faecf67b4fe263f82d5412916c1ffd97c8cb7fb814b8444");
    check_vector(2048,   "e776b6028c7cd22a4d0ba182a8bf62205d2ef576467e838ed6f2529b85fba24a");
    check_vector(3072,   "b98cb0ff3623be03326b373de6b9095218513e64f1ee2edd2525c7ad1e5cffd2");
    check_vector(100000, "d93c23eedaf165a7e0be908ba86f1a7a520d568d2d13cde787c8580c5c72cc54");
    check_typed_helpers();

    if (failures != 0) {
        fprintf(stderr, "%d BLAKE3 test(s) failed\n", failures);
        return 1;
    }
    return 0;
}
