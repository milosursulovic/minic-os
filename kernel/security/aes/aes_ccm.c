// Hand-written AES-CCM, fixed to CCMP's M=8/L=2 parameters (NIST SP
// 800-38C) - see aes_ccm.h.

#include "aes_ccm.h"

static void build_b0(const uint8_t nonce[AES_CCM_NONCE_LEN], uint32_t msg_len, bool has_aad, uint8_t out[16]) {
    out[0] = (uint8_t) ((has_aad ? 0x40 : 0) | (3 << 3) | 1);  // Adata | (M-2)/2=3 | L-1=1
    int i = 0;
    while (i < AES_CCM_NONCE_LEN) {
        out[1 + i] = nonce[i];
        i = i + 1;
    }
    out[14] = (uint8_t) (msg_len >> 8);
    out[15] = (uint8_t) msg_len;
}

static void build_a(const uint8_t nonce[AES_CCM_NONCE_LEN], uint32_t counter, uint8_t out[16]) {
    out[0] = 0x01;  // L-1=1, no Adata/M fields in a counter block
    int i = 0;
    while (i < AES_CCM_NONCE_LEN) {
        out[1 + i] = nonce[i];
        i = i + 1;
    }
    out[14] = (uint8_t) (counter >> 8);
    out[15] = (uint8_t) counter;
}

static void xor_block(uint8_t* dst, const uint8_t* src, uint32_t n) {
    uint32_t i = 0;
    while (i < n) {
        dst[i] = dst[i] ^ src[i];
        i = i + 1;
    }
}

// CBC-MAC over B0, the length-prefixed+padded AAD, then the
// length-padded message (the real plaintext, per CCM's own definition -
// callers must pass plaintext even when verifying a decrypt, never
// ciphertext).
static void cbc_mac(const uint8_t round_keys[AES128_ROUND_KEY_BYTES], const uint8_t nonce[AES_CCM_NONCE_LEN],
                     const uint8_t* aad, uint32_t aad_len, const uint8_t* msg, uint32_t msg_len, uint8_t mac_out[16]) {
    uint8_t x[16];
    uint8_t b0[16];
    build_b0(nonce, msg_len, aad_len > 0, b0);
    aes128_encrypt_block(round_keys, b0, x);

    if (aad_len > 0) {
        uint8_t block[16];
        uint32_t i = 0;
        while (i < 16) {
            block[i] = 0;
            i = i + 1;
        }
        block[0] = (uint8_t) (aad_len >> 8);
        block[1] = (uint8_t) aad_len;
        uint32_t filled = 2;
        uint32_t consumed = 0;
        while (consumed < aad_len) {
            while (filled < 16 && consumed < aad_len) {
                block[filled] = aad[consumed];
                filled = filled + 1;
                consumed = consumed + 1;
            }
            xor_block(x, block, 16);
            uint8_t enc[16];
            aes128_encrypt_block(round_keys, x, enc);
            i = 0;
            while (i < 16) {
                x[i] = enc[i];
                i = i + 1;
            }
            filled = 0;
            i = 0;
            while (i < 16) {
                block[i] = 0;
                i = i + 1;
            }
        }
    }

    uint32_t consumed = 0;
    while (consumed < msg_len) {
        uint8_t block[16];
        uint32_t i = 0;
        while (i < 16) {
            block[i] = 0;
            i = i + 1;
        }
        uint32_t chunk = msg_len - consumed;
        if (chunk > 16) {
            chunk = 16;
        }
        i = 0;
        while (i < chunk) {
            block[i] = msg[consumed + i];
            i = i + 1;
        }
        xor_block(x, block, 16);
        uint8_t enc[16];
        aes128_encrypt_block(round_keys, x, enc);
        i = 0;
        while (i < 16) {
            x[i] = enc[i];
            i = i + 1;
        }
        consumed = consumed + chunk;
    }
    // msg_len==0 (never real for CCMP data, but handled honestly) still
    // needs the B0-only MAC already computed above - nothing further.

    int i = 0;
    while (i < 16) {
        mac_out[i] = x[i];
        i = i + 1;
    }
}

static void ctr_crypt(const uint8_t round_keys[AES128_ROUND_KEY_BYTES], const uint8_t nonce[AES_CCM_NONCE_LEN],
                       const uint8_t* in, uint32_t len, uint8_t* out) {
    uint32_t consumed = 0;
    uint32_t counter = 1;
    while (consumed < len) {
        uint8_t a[16];
        build_a(nonce, counter, a);
        uint8_t s[16];
        aes128_encrypt_block(round_keys, a, s);
        uint32_t chunk = len - consumed;
        if (chunk > 16) {
            chunk = 16;
        }
        uint32_t i = 0;
        while (i < chunk) {
            out[consumed + i] = in[consumed + i] ^ s[i];
            i = i + 1;
        }
        consumed = consumed + chunk;
        counter = counter + 1;
    }
}

static void mic_mask(const uint8_t round_keys[AES128_ROUND_KEY_BYTES], const uint8_t nonce[AES_CCM_NONCE_LEN],
                      uint8_t mask_out[AES_CCM_MIC_LEN]) {
    uint8_t a0[16];
    build_a(nonce, 0, a0);
    uint8_t s0[16];
    aes128_encrypt_block(round_keys, a0, s0);
    int i = 0;
    while (i < AES_CCM_MIC_LEN) {
        mask_out[i] = s0[i];
        i = i + 1;
    }
}

void aes_ccm_encrypt(const uint8_t round_keys[AES128_ROUND_KEY_BYTES], const uint8_t nonce[AES_CCM_NONCE_LEN],
                      const uint8_t* aad, uint32_t aad_len, const uint8_t* plaintext, uint32_t len,
                      uint8_t* out, uint8_t mic_out[AES_CCM_MIC_LEN]) {
    uint8_t mac[16];
    cbc_mac(round_keys, nonce, aad, aad_len, plaintext, len, mac);

    ctr_crypt(round_keys, nonce, plaintext, len, out);

    uint8_t mask[AES_CCM_MIC_LEN];
    mic_mask(round_keys, nonce, mask);
    int i = 0;
    while (i < AES_CCM_MIC_LEN) {
        mic_out[i] = mac[i] ^ mask[i];
        i = i + 1;
    }
}

bool aes_ccm_decrypt(const uint8_t round_keys[AES128_ROUND_KEY_BYTES], const uint8_t nonce[AES_CCM_NONCE_LEN],
                      const uint8_t* aad, uint32_t aad_len, const uint8_t* ciphertext, uint32_t len,
                      const uint8_t mic_in[AES_CCM_MIC_LEN], uint8_t* out) {
    ctr_crypt(round_keys, nonce, ciphertext, len, out);

    uint8_t mac[16];
    cbc_mac(round_keys, nonce, aad, aad_len, out, len, mac);

    uint8_t mask[AES_CCM_MIC_LEN];
    mic_mask(round_keys, nonce, mask);

    int i = 0;
    while (i < AES_CCM_MIC_LEN) {
        if ((uint8_t) (mac[i] ^ mask[i]) != mic_in[i]) {
            return false;
        }
        i = i + 1;
    }
    return true;
}
