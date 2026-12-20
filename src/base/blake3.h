/*
 * base/blake3.h - Clean-room standalone C23 implementation of BLAKE3 (32-byte
 * digest). Zero external dependencies beyond the C standard library.
 */

#ifndef XO_BASE_BLAKE3_H
#define XO_BASE_BLAKE3_H

#include <stddef.h>
#include <stdint.h>

static constexpr size_t XO_BLAKE3_OUT_LEN = 32;
static constexpr size_t XO_BLAKE3_KEY_LEN = 32;
static constexpr size_t XO_BLAKE3_BLOCK_LEN = 64;
static constexpr size_t XO_BLAKE3_CHUNK_LEN = 1024;
static constexpr size_t XO_BLAKE3_MAX_DEPTH = 54;

typedef struct xo_blake3_t {
    uint32_t cv[8];
    uint8_t buf[XO_BLAKE3_BLOCK_LEN];
    uint8_t buf_len;
    uint8_t blocks_compressed;
    uint64_t chunk_counter;
    uint32_t cv_stack_len;
    uint32_t cv_stack[XO_BLAKE3_MAX_DEPTH * 8];
} xo_blake3_t;

void xo_blake3_init(xo_blake3_t *h);
void xo_blake3_update(xo_blake3_t *h, const void *data, size_t len);
void xo_blake3_final(const xo_blake3_t *h, uint8_t out[XO_BLAKE3_OUT_LEN]);

/* Convenience one-shot hash helper. */
void xo_blake3_hash(const void *data, size_t len, uint8_t out[XO_BLAKE3_OUT_LEN]);

/* Formats a 32-byte digest as 64 lowercase hex chars + NUL (`buf` >= 65). */
void xo_blake3_hex(const uint8_t digest[XO_BLAKE3_OUT_LEN], char buf[65]);

/* Convenience typed writers used by canonical IR hashing. */
void xo_blake3_u8(xo_blake3_t *h, uint8_t v);
void xo_blake3_u32(xo_blake3_t *h, uint32_t v);
void xo_blake3_u64(xo_blake3_t *h, uint64_t v);
void xo_blake3_bytes(xo_blake3_t *h, const void *data, size_t len);

#endif
