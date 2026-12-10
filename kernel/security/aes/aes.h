#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

// Hand-written AES-128 (Rijndael), FIPS-197 - block encrypt/decrypt, for
// WiFi's CCMP (aes_ccm.h) and key unwrap (aes_keywrap.h). TLS uses
// proc/lib/crypto/aes.c (AES-128/256-GCM) instead.

#define AES128_ROUND_KEY_BYTES 176  // 11 round keys * 16 bytes

void aes128_key_expand(const uint8_t key[16], uint8_t round_keys[AES128_ROUND_KEY_BYTES]);
void aes128_encrypt_block(const uint8_t round_keys[AES128_ROUND_KEY_BYTES], const uint8_t in[16], uint8_t out[16]);
void aes128_decrypt_block(const uint8_t round_keys[AES128_ROUND_KEY_BYTES], const uint8_t in[16], uint8_t out[16]);

#pragma GCC visibility pop
