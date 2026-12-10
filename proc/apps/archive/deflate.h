#pragma once
#include <stdbool.h>
#include <stdint.h>

// Hand-written DEFLATE (RFC 1951) compressor for the Archive Manager's
// ZIP writer: LZ77 over a 32KB window (hash chains on 3-byte prefixes,
// lazy-free greedy matching) and the spec's fixed Huffman codes, one
// block. The counterpart of proc/lib/inflate/inflate.c - every table here
// (length/distance bases, the fixed code lengths) is an RFC constant.
//
// deflate_compress() writes at most dst_cap bytes and returns false if
// the output doesn't fit (the caller then stores the data uncompressed,
// which a ZIP entry allows - method 0). It works in a caller-provided
// deflate_state (256KB - too big to sit in the app's own image).

#define DEFLATE_WINDOW 32768
#define DEFLATE_HASH_BITS 15
#define DEFLATE_HASH_SIZE (1u << DEFLATE_HASH_BITS)
#define DEFLATE_MAX_CHAIN 64
#define DEFLATE_MIN_MATCH 3
#define DEFLATE_MAX_MATCH 258

static const uint16_t DEFLATE_LENGTH_BASE[29] = {
    3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27,
    31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258,
};
static const uint8_t DEFLATE_LENGTH_EXTRA[29] = {
    0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
    2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0,
};
static const uint16_t DEFLATE_DIST_BASE[30] = {
    1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129,
    193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577,
};
static const uint8_t DEFLATE_DIST_EXTRA[30] = {
    0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6,
    6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13,
};

typedef struct {
    uint8_t* out;
    uint32_t cap;
    uint32_t pos;
    uint32_t bitbuf;
    uint32_t bitcount;
    bool overflow;
} deflate_writer;

// The match finder's state: newest position per hash, and the previous
// position with the same hash for every window slot.
typedef struct {
    int32_t head[DEFLATE_HASH_SIZE];
    int32_t prev[DEFLATE_WINDOW];
} deflate_state;

static void deflate_put_bits(deflate_writer* w, uint32_t value, uint32_t count) {
    w->bitbuf |= value << w->bitcount;
    w->bitcount += count;
    while (w->bitcount >= 8) {
        if (w->pos >= w->cap) {
            w->overflow = true;
        } else {
            w->out[w->pos++] = (uint8_t) w->bitbuf;
        }
        w->bitbuf >>= 8;
        w->bitcount -= 8;
    }
}

// Huffman codes go out most-significant bit first: reversed into the
// LSB-first bit stream.
static void deflate_put_code(deflate_writer* w, uint32_t code, uint32_t length) {
    uint32_t reversed = 0;
    for (uint32_t i = 0; i < length; i++) {
        reversed = (reversed << 1) | ((code >> i) & 1u);
    }
    deflate_put_bits(w, reversed, length);
}

// The fixed literal/length code (RFC 1951 3.2.6).
static void deflate_put_literal(deflate_writer* w, uint32_t symbol) {
    if (symbol <= 143) {
        deflate_put_code(w, 0x30 + symbol, 8);
    } else if (symbol <= 255) {
        deflate_put_code(w, 0x190 + (symbol - 144), 9);
    } else if (symbol <= 279) {
        deflate_put_code(w, symbol - 256, 7);
    } else {
        deflate_put_code(w, 0xC0 + (symbol - 280), 8);
    }
}

static void deflate_put_match(deflate_writer* w, uint32_t length, uint32_t distance) {
    uint32_t li = 28;
    while (DEFLATE_LENGTH_BASE[li] > length) {
        li--;
    }
    deflate_put_literal(w, 257 + li);
    deflate_put_bits(w, length - DEFLATE_LENGTH_BASE[li], DEFLATE_LENGTH_EXTRA[li]);
    uint32_t di = 29;
    while (DEFLATE_DIST_BASE[di] > distance) {
        di--;
    }
    deflate_put_code(w, di, 5);  // fixed distance codes: 5 bits each
    deflate_put_bits(w, distance - DEFLATE_DIST_BASE[di], DEFLATE_DIST_EXTRA[di]);
}

static uint32_t deflate_hash(const uint8_t* p) {
    uint32_t v = ((uint32_t) p[0] << 16) | ((uint32_t) p[1] << 8) | p[2];
    return (v * 2654435761u) >> (32 - DEFLATE_HASH_BITS);
}

static bool deflate_compress(deflate_state* st, const uint8_t* src, uint32_t len, uint8_t* dst, uint32_t dst_cap,
                             uint32_t* out_len) {
    deflate_writer w;
    w.out = dst;
    w.cap = dst_cap;
    w.pos = 0;
    w.bitbuf = 0;
    w.bitcount = 0;
    w.overflow = false;
    for (uint32_t i = 0; i < DEFLATE_HASH_SIZE; i++) {
        st->head[i] = -1;
    }
    deflate_put_bits(&w, 1, 1);  // BFINAL: the only block
    deflate_put_bits(&w, 1, 2);  // BTYPE 01: fixed Huffman codes

    uint32_t pos = 0;
    while (pos < len && !w.overflow) {
        uint32_t best_len = 0;
        uint32_t best_dist = 0;
        if (pos + DEFLATE_MIN_MATCH <= len) {
            uint32_t h = deflate_hash(&src[pos]);
            int32_t candidate = st->head[h];
            uint32_t max_len = len - pos < DEFLATE_MAX_MATCH ? len - pos : DEFLATE_MAX_MATCH;
            for (int chain = 0; candidate >= 0 && chain < DEFLATE_MAX_CHAIN; chain++) {
                uint32_t dist = pos - (uint32_t) candidate;
                if (dist > DEFLATE_WINDOW) {
                    break;
                }
                uint32_t n = 0;
                while (n < max_len && src[candidate + n] == src[pos + n]) {
                    n++;
                }
                if (n > best_len) {
                    best_len = n;
                    best_dist = dist;
                    if (n == max_len) {
                        break;
                    }
                }
                candidate = st->prev[candidate % DEFLATE_WINDOW];
            }
        }
        uint32_t advance;
        if (best_len >= DEFLATE_MIN_MATCH) {
            deflate_put_match(&w, best_len, best_dist);
            advance = best_len;
        } else {
            deflate_put_literal(&w, src[pos]);
            advance = 1;
        }
        // Every position passed is inserted into the hash chains.
        for (uint32_t i = 0; i < advance; i++, pos++) {
            if (pos + DEFLATE_MIN_MATCH <= len) {
                uint32_t h = deflate_hash(&src[pos]);
                st->prev[pos % DEFLATE_WINDOW] = st->head[h];
                st->head[h] = (int32_t) pos;
            }
        }
    }
    deflate_put_literal(&w, 256);  // end of block
    deflate_put_bits(&w, 0, 7);    // flush the last partial byte
    if (w.overflow) {
        return false;
    }
    *out_len = w.pos;
    return true;
}
