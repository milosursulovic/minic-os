#include "chacha20.h"

static uint32_t rotl32(uint32_t v, int n) {
    return (v << n) | (v >> (32 - n));
}

#define QUARTER_ROUND(a, b, c, d) \
    do {                          \
        a += b;                   \
        d ^= a;                   \
        d = rotl32(d, 16);        \
        c += d;                   \
        b ^= c;                   \
        b = rotl32(b, 12);        \
        a += b;                   \
        d ^= a;                   \
        d = rotl32(d, 8);         \
        c += d;                   \
        b ^= c;                   \
        b = rotl32(b, 7);         \
    } while (0)

void chacha20_block(const uint32_t key[8], uint32_t counter, const uint32_t nonce[3], uint8_t out[64]) {
    uint32_t state[16];
    // "expand 32-byte k"
    state[0] = 0x61707865;
    state[1] = 0x3320646e;
    state[2] = 0x79622d32;
    state[3] = 0x6b206574;
    for (int i = 0; i < 8; i++) {
        state[4 + i] = key[i];
    }
    state[12] = counter;
    state[13] = nonce[0];
    state[14] = nonce[1];
    state[15] = nonce[2];

    uint32_t x[16];
    for (int i = 0; i < 16; i++) {
        x[i] = state[i];
    }
    for (int round = 0; round < 10; round++) {  // 20 rounds: column + diagonal, 10 times
        QUARTER_ROUND(x[0], x[4], x[8], x[12]);
        QUARTER_ROUND(x[1], x[5], x[9], x[13]);
        QUARTER_ROUND(x[2], x[6], x[10], x[14]);
        QUARTER_ROUND(x[3], x[7], x[11], x[15]);
        QUARTER_ROUND(x[0], x[5], x[10], x[15]);
        QUARTER_ROUND(x[1], x[6], x[11], x[12]);
        QUARTER_ROUND(x[2], x[7], x[8], x[13]);
        QUARTER_ROUND(x[3], x[4], x[9], x[14]);
    }
    for (int i = 0; i < 16; i++) {
        uint32_t v = x[i] + state[i];
        out[4 * i] = (uint8_t) v;
        out[4 * i + 1] = (uint8_t) (v >> 8);
        out[4 * i + 2] = (uint8_t) (v >> 16);
        out[4 * i + 3] = (uint8_t) (v >> 24);
    }
}
