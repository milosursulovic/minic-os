#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// AES-128/192/256 block encryption (FIPS-197) and AES-GCM (NIST SP
// 800-38D). Only the forward cipher: GCM (TLS 1.3's AES suites) never
// decrypts a block.
//
// Timing: SubBytes reads a 256-byte table indexed by key-dependent bytes,
// so cache timing can leak key bits to code sharing the CPU. GHASH below
// is constant-time. AES-NI (not used yet) would remove the table.

#pragma GCC visibility push(hidden)

typedef struct {
    int rounds;              // 10, 12 or 14
    uint8_t rk[15 * 16];     // round keys
} aes_key;

// false unless key_len is 16, 24 or 32.
bool aes_init(aes_key* key, const uint8_t* bytes, size_t key_len);
void aes_encrypt_block(const aes_key* key, const uint8_t in[16], uint8_t out[16]);

// GCM with any IV length >= 1 (TLS uses 12) and a tag of tag_len bytes
// (4..16). Encrypt writes len bytes to out and the tag; decrypt checks the
// tag in constant time first and writes out only if it matches.
// out may equal in.
bool aes_gcm_encrypt(const uint8_t* key, size_t key_len, const uint8_t* iv, size_t iv_len,
                     const uint8_t* aad, size_t aad_len, const uint8_t* in, size_t len,
                     uint8_t* out, uint8_t* tag, size_t tag_len);
bool aes_gcm_decrypt(const uint8_t* key, size_t key_len, const uint8_t* iv, size_t iv_len,
                     const uint8_t* aad, size_t aad_len, const uint8_t* in, size_t len,
                     const uint8_t* tag, size_t tag_len, uint8_t* out);

#pragma GCC visibility pop
