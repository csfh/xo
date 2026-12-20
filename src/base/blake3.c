/*
 * base/blake3.c - Clean-room scalar C23 implementation of BLAKE3.
 *
 * Implements the official BLAKE3 specification (single-threaded, unkeyed,
 * 32-byte output) using the standard IV, message schedule, 7-round mixing
 * function, chunk chaining values, and Merkle parent stack.
 */

#include "base/blake3.h"

#include <string.h>

static constexpr uint32_t IV[8] = {
    0x6A09E667u, 0xBB67AE85u, 0x3C6EF372u, 0xA54FF53Au,
    0x510E527Fu, 0x9B05688Cu, 0x1F83D9ABu, 0x5BE0CD19u,
};

static constexpr uint8_t MSG_PERM[16] = {
    2, 6, 3, 10, 7, 0, 4, 13, 1, 11, 12, 5, 9, 14, 15, 8,
};

enum : uint32_t {
    CHUNK_START = 1u << 0,
    CHUNK_END   = 1u << 1,
    PARENT      = 1u << 2,
    ROOT        = 1u << 3,
};

static inline uint32_t rotr32(uint32_t x, unsigned n) {
    return (x >> n) | (x << (32u - n));
}

static inline uint32_t load_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static inline void store_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static inline void g_mix(uint32_t s[16], size_t a, size_t b, size_t c, size_t d,
                         uint32_t mx, uint32_t my) {
    s[a] = s[a] + s[b] + mx;
    s[d] = rotr32(s[d] ^ s[a], 16);
    s[c] = s[c] + s[d];
    s[b] = rotr32(s[b] ^ s[c], 12);
    s[a] = s[a] + s[b] + my;
    s[d] = rotr32(s[d] ^ s[a], 8);
    s[c] = s[c] + s[d];
    s[b] = rotr32(s[b] ^ s[c], 7);
}

static void round_fn(uint32_t s[16], const uint32_t m[16]) {
    g_mix(s, 0, 4, 8, 12, m[0], m[1]);
    g_mix(s, 1, 5, 9, 13, m[2], m[3]);
    g_mix(s, 2, 6, 10, 14, m[4], m[5]);
    g_mix(s, 3, 7, 11, 15, m[6], m[7]);
    g_mix(s, 0, 5, 10, 15, m[8], m[9]);
    g_mix(s, 1, 6, 11, 12, m[10], m[11]);
    g_mix(s, 2, 7, 8, 13, m[12], m[13]);
    g_mix(s, 3, 4, 9, 14, m[14], m[15]);
}

static void permute(uint32_t m[16]) {
    uint32_t tmp[16];
    for (size_t i = 0; i < 16; i++) {
        tmp[i] = m[MSG_PERM[i]];
    }
    memcpy(m, tmp, sizeof tmp);
}

static void compress(const uint32_t cv[8], const uint8_t block[XO_BLAKE3_BLOCK_LEN],
                     uint8_t block_len, uint64_t counter, uint32_t flags,
                     uint32_t out[16]) {
    uint32_t m[16];
    for (size_t i = 0; i < 16; i++) {
        m[i] = load_le32(block + i * 4);
    }
    uint32_t s[16] = {
        cv[0], cv[1], cv[2], cv[3], cv[4], cv[5], cv[6], cv[7],
        IV[0], IV[1], IV[2], IV[3],
        (uint32_t)(counter & 0xFFFFFFFFu),
        (uint32_t)(counter >> 32),
        (uint32_t)block_len,
        flags,
    };
    for (int r = 0; r < 7; r++) {
        round_fn(s, m);
        if (r < 6) {
            permute(m);
        }
    }
    for (size_t i = 0; i < 8; i++) {
        s[i] ^= s[i + 8];
        s[i + 8] ^= cv[i];
    }
    memcpy(out, s, sizeof s);
}

static void parent_cv(const uint32_t left[8], const uint32_t right[8], uint32_t out[8]) {
    uint8_t block[XO_BLAKE3_BLOCK_LEN];
    for (size_t i = 0; i < 8; i++) {
        store_le32(block + i * 4, left[i]);
        store_le32(block + (i + 8) * 4, right[i]);
    }
    uint32_t words[16];
    compress(IV, block, XO_BLAKE3_BLOCK_LEN, 0, PARENT, words);
    memcpy(out, words, 8 * sizeof(uint32_t));
}

static void push_cv(xo_blake3_t *h, const uint32_t new_cv[8], uint64_t total_chunks) {
    uint32_t cur[8];
    memcpy(cur, new_cv, sizeof cur);
    while ((total_chunks & 1u) == 0u && h->cv_stack_len > 0) {
        h->cv_stack_len--;
        uint32_t left[8];
        memcpy(left, &h->cv_stack[h->cv_stack_len * 8], sizeof left);
        parent_cv(left, cur, cur);
        total_chunks >>= 1;
    }
    memcpy(&h->cv_stack[h->cv_stack_len * 8], cur, sizeof cur);
    h->cv_stack_len++;
}

static uint32_t chunk_start_flag(const xo_blake3_t *h) {
    return h->blocks_compressed == 0 ? CHUNK_START : 0u;
}

void xo_blake3_init(xo_blake3_t *h) {
    memset(h, 0, sizeof *h);
    memcpy(h->cv, IV, sizeof IV);
}

void xo_blake3_update(xo_blake3_t *h, const void *data, size_t len) {
    const uint8_t *in = (const uint8_t *)data;
    while (len > 0) {
        /* If the buffer holds a full block and more input arrives, compress it now:
         * the 16th block ends the chunk and pushes its CV onto the Merkle stack. */
        if (h->buf_len == XO_BLAKE3_BLOCK_LEN) {
            uint32_t words[16];
            bool last_in_chunk =
                h->blocks_compressed == (XO_BLAKE3_CHUNK_LEN / XO_BLAKE3_BLOCK_LEN) - 1;
            uint32_t flags = chunk_start_flag(h) | (last_in_chunk ? CHUNK_END : 0u);
            compress(h->cv, h->buf, XO_BLAKE3_BLOCK_LEN, h->chunk_counter, flags, words);
            h->buf_len = 0;
            if (last_in_chunk) {
                push_cv(h, words, h->chunk_counter + 1);
                h->chunk_counter++;
                memcpy(h->cv, IV, sizeof IV);
                h->blocks_compressed = 0;
            } else {
                memcpy(h->cv, words, sizeof h->cv);
                h->blocks_compressed++;
            }
        }
        size_t want = XO_BLAKE3_BLOCK_LEN - h->buf_len;
        size_t take = len < want ? len : want;
        memcpy(h->buf + h->buf_len, in, take);
        h->buf_len = (uint8_t)(h->buf_len + take);
        in += take;
        len -= take;
    }
}

void xo_blake3_final(const xo_blake3_t *h, uint8_t out[XO_BLAKE3_OUT_LEN]) {
    uint8_t last_block[XO_BLAKE3_BLOCK_LEN] = {0};
    memcpy(last_block, h->buf, h->buf_len);
    uint32_t flags = chunk_start_flag(h) | CHUNK_END;
    uint32_t words[16];

    if (h->cv_stack_len == 0) {
        compress(h->cv, last_block, h->buf_len, h->chunk_counter, flags | ROOT, words);
    } else {
        compress(h->cv, last_block, h->buf_len, h->chunk_counter, flags, words);
        uint32_t cur[8];
        memcpy(cur, words, sizeof cur);
        uint32_t depth = h->cv_stack_len;
        while (depth > 0) {
            depth--;
            uint32_t left[8];
            memcpy(left, &h->cv_stack[depth * 8], sizeof left);
            uint8_t pblock[XO_BLAKE3_BLOCK_LEN];
            for (size_t i = 0; i < 8; i++) {
                store_le32(pblock + i * 4, left[i]);
                store_le32(pblock + (i + 8) * 4, cur[i]);
            }
            uint32_t pflags = PARENT | (depth == 0 ? ROOT : 0u);
            compress(IV, pblock, XO_BLAKE3_BLOCK_LEN, 0, pflags, words);
            memcpy(cur, words, sizeof cur);
        }
    }
    for (size_t i = 0; i < 8; i++) {
        store_le32(out + i * 4, words[i]);
    }
}

void xo_blake3_hash(const void *data, size_t len, uint8_t out[XO_BLAKE3_OUT_LEN]) {
    xo_blake3_t h;
    xo_blake3_init(&h);
    xo_blake3_update(&h, data, len);
    xo_blake3_final(&h, out);
}

void xo_blake3_hex(const uint8_t digest[XO_BLAKE3_OUT_LEN], char buf[65]) {
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < XO_BLAKE3_OUT_LEN; i++) {
        buf[i * 2] = hex[(digest[i] >> 4) & 0xFu];
        buf[i * 2 + 1] = hex[digest[i] & 0xFu];
    }
    buf[64] = '\0';
}

void xo_blake3_u8(xo_blake3_t *h, uint8_t v) {
    xo_blake3_update(h, &v, 1);
}

void xo_blake3_u32(xo_blake3_t *h, uint32_t v) {
    uint8_t b[4];
    store_le32(b, v);
    xo_blake3_update(h, b, 4);
}

void xo_blake3_u64(xo_blake3_t *h, uint64_t v) {
    uint8_t b[8];
    store_le32(b, (uint32_t)(v & 0xFFFFFFFFu));
    store_le32(b + 4, (uint32_t)(v >> 32));
    xo_blake3_update(h, b, 8);
}

void xo_blake3_bytes(xo_blake3_t *h, const void *data, size_t len) {
    xo_blake3_u64(h, (uint64_t)len);
    if (len > 0 && data != nullptr) {
        xo_blake3_update(h, data, len);
    }
}
