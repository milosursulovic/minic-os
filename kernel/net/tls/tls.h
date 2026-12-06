#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../tcp/tcp.h"
#include "../../security/bignum/bignum.h"
#include "../../security/hash/sha256.h"

#pragma GCC visibility push(hidden)

// Hand-written TLS 1.2 client - TLS_RSA_WITH_AES_128_CBC_SHA256 only, no
// extensions/resumption/renegotiation. See kernel/net/tls/tls.c's own
// top-of-file comment for the real, stated scope limits (trust-on-first-use
// certificate acceptance, non-cryptographic RNG) - this proves the
// hand-written protocol/crypto stack is wire-correct and interoperable
// with a real, independent TLS implementation, not production security.

typedef struct {
    tcp_conn_t tcp;

    uint8_t client_random[32];
    uint8_t server_random[32];

    uint8_t master_secret[48];
    uint8_t client_write_mac_key[32];
    uint8_t server_write_mac_key[32];
    uint8_t client_write_key[16];
    uint8_t server_write_key[16];
    uint8_t client_round_keys[176];
    uint8_t server_round_keys[176];

    uint64_t client_seq_num;
    uint64_t server_seq_num;

    sha256_ctx transcript;  // running hash of every Handshake-type message, both directions
} tls_conn_t;

// Full handshake: ClientHello -> ServerHello/Certificate/ServerHelloDone ->
// ClientKeyExchange -> ChangeCipherSpec+Finished -> verify server's
// ChangeCipherSpec+Finished. Returns true only if the server's Finished
// verify_data matches - a real, decisive cryptographic proof every prior
// step (RSA encrypt, PRF/key derivation, AES-CBC, HMAC, transcript
// hashing) was correct and interoperated with the real peer.
bool tls_connect(uint8_t* ip, uint16_t port, tls_conn_t* conn);

bool tls_send(tls_conn_t* conn, const uint8_t* data, uint16_t len);
bool tls_receive(tls_conn_t* conn, uint8_t* buf, uint16_t max_len, uint64_t timeout_ticks, uint16_t* len_out);
void tls_close(tls_conn_t* conn);

#pragma GCC visibility pop
