#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// ChaCha20 stream cipher, Poly1305 and the ChaCha20-Poly1305 AEAD
// (RFC 8439). The block function is the kernel's
// (kernel/security/chacha20/chacha20.c) - the same source, built into
// ring3 as well.

#pragma GCC visibility push(hidden)

// XORs the keystream starting at block `counter` into in -> out.
void chacha20_xor(const uint8_t key[32], const uint8_t nonce[12], uint32_t counter,
                  const uint8_t* in, size_t len, uint8_t* out);

void poly1305_mac(const uint8_t key[32], const uint8_t* msg, size_t len, uint8_t tag[16]);

// 12-byte nonce, 16-byte tag. Decrypt checks the tag in constant time
// first and writes out only if it matches. out may equal in.
void chacha20_poly1305_encrypt(const uint8_t key[32], const uint8_t nonce[12], const uint8_t* aad, size_t aad_len,
                               const uint8_t* in, size_t len, uint8_t* out, uint8_t tag[16]);
bool chacha20_poly1305_decrypt(const uint8_t key[32], const uint8_t nonce[12], const uint8_t* aad, size_t aad_len,
                               const uint8_t* in, size_t len, const uint8_t tag[16], uint8_t* out);

#pragma GCC visibility pop
