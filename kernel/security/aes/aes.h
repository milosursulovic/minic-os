#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

// Hand-written AES-128 (Rijndael), FIPS-197 - block encrypt/decrypt plus a
// CBC-mode wrapper with PKCS#7 padding. Used by kernel/net/tls/tls.c's
// TLS_RSA_WITH_AES_128_CBC_SHA256 cipher suite - no other AES key size is
// needed anywhere in this kernel yet.

#define AES128_ROUND_KEY_BYTES 176  // 11 round keys * 16 bytes

void aes128_key_expand(const uint8_t key[16], uint8_t round_keys[AES128_ROUND_KEY_BYTES]);
void aes128_encrypt_block(const uint8_t round_keys[AES128_ROUND_KEY_BYTES], const uint8_t in[16], uint8_t out[16]);
void aes128_decrypt_block(const uint8_t round_keys[AES128_ROUND_KEY_BYTES], const uint8_t in[16], uint8_t out[16]);

// CBC mode. `in_len` must be a multiple of 16 for the raw (non-padding)
// variants. The `_pkcs7` variants add/remove PKCS#7 padding themselves;
// `out` must have room for `in_len` rounded up to the next 16-byte
// boundary (padding always adds 1-16 bytes, never zero).
void aes128_cbc_encrypt(const uint8_t round_keys[AES128_ROUND_KEY_BYTES], const uint8_t iv[16],
                         const uint8_t* in, int in_len, uint8_t* out);
void aes128_cbc_decrypt(const uint8_t round_keys[AES128_ROUND_KEY_BYTES], const uint8_t iv[16],
                         const uint8_t* in, int in_len, uint8_t* out);

// TLS 1.2 CBC record padding (RFC 5246 6.2.3.2) - NOT the same as standard
// PKCS#7, despite looking almost identical: TLS's trailing padding_length
// byte counts as one of the added bytes, so block-aligned input's minimum
// valid padding_length is block_size-1 (15), not a full extra block (16)
// the way real PKCS#7 requires. Confirmed empirically against a real
// openssl TLS 1.2 session (padding_length=0x0f observed for a 48-byte
// content+MAC, exactly matching this formula, not plain PKCS#7 - an
// earlier, incorrect PKCS#7-based implementation caused every real
// handshake to fail server-side MAC verification despite every other
// primitive - RSA, PRF/key derivation, HMAC - independently verifying
// correct).
int aes128_cbc_encrypt_tls(const uint8_t round_keys[AES128_ROUND_KEY_BYTES], const uint8_t iv[16],
                            const uint8_t* in, int in_len, uint8_t* out, int out_capacity);
int aes128_cbc_decrypt_tls(const uint8_t round_keys[AES128_ROUND_KEY_BYTES], const uint8_t iv[16],
                            const uint8_t* in, int in_len, uint8_t* out);

#pragma GCC visibility pop
