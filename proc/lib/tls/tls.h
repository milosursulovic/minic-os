#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "cert_verify.h"
#include "../crypto/hash.h"

// TLS client: TLS 1.3 (RFC 8446) with a TLS 1.2 fallback limited to
// forward-secret AEAD suites (ECDHE with AES-GCM or ChaCha20-Poly1305,
// RFC 5246 / 8422 / 5288 / 7905, extended master secret per RFC 7627).
// SNI, ALPN "http/1.1", full certificate path validation (cert_verify.h).
// No session resumption, no 0-RTT, no client certificates (an empty one
// is sent if the server asks), no renegotiation.
//
// The transport and the clock come from the caller (tls_config), so the
// same code runs over ring3 sockets and over host sockets in the test
// harness. One connection is one tls_conn the caller allocates (~90KB,
// keep it off the stack).

#pragma GCC visibility push(hidden)

#define TLS_VERSION_12 0x0303
#define TLS_VERSION_13 0x0304

#define TLS_MAX_PLAINTEXT 16384
#define TLS_RECORD_BUFFER (5 + TLS_MAX_PLAINTEXT + 2048)  // 1.2 allows 2048 of expansion
#define TLS_HANDSHAKE_BUFFER (48 * 1024)                  // certificate chains of real sites fit
#define TLS_MAX_CHAIN 8

typedef enum {
    TLS_OK = 0,
    TLS_ERR_IO,            // the transport failed or timed out
    TLS_ERR_CLOSED,        // the peer closed the connection mid-handshake
    TLS_ERR_DECODE,        // malformed message
    TLS_ERR_UNEXPECTED,    // a message out of order
    TLS_ERR_ALERT,         // the server sent a fatal alert (alert_code)
    TLS_ERR_NEGOTIATION,   // no version, suite, group or signature scheme in common
    TLS_ERR_CERTIFICATE,   // path validation failed (cert_error)
    TLS_ERR_SIGNATURE,     // CertificateVerify / ServerKeyExchange signature invalid
    TLS_ERR_FINISHED,      // the server's Finished didn't verify
    TLS_ERR_RECORD_MAC,    // a record failed to decrypt
    TLS_ERR_DOWNGRADE,     // TLS 1.2 ServerHello carried the TLS 1.3 downgrade marker
    TLS_ERR_ALPN,          // the server picked a protocol we didn't offer
    TLS_ERR_STATE,         // read/write on a connection that isn't open
} tls_error;

typedef struct {
    // Transport. send returns the bytes taken (or < 0); recv returns > 0
    // bytes, 0 when the peer closed, < 0 on error or timeout.
    int (*send)(void* ctx, const uint8_t* data, size_t len);
    int (*recv)(void* ctx, uint8_t* buf, size_t len);
    void* io_ctx;
    bool (*random)(uint8_t* buf, size_t len);  // cryptographic randomness
    const cert_roots* roots;
    const char* host;       // SNI (unless an IP address) and certificate name check
    int64_t now;            // Unix seconds, for certificate validity
    uint16_t max_version;   // TLS_VERSION_13, or TLS_VERSION_12 to stop there
} tls_config;

typedef struct {
    int aead;               // 0 = plaintext
    uint8_t key[32];
    size_t key_len;
    uint8_t iv[12];
    uint64_t seq;
} tls_cipher;

typedef struct {
    tls_config cfg;
    tls_error error;
    cert_error cert_error;
    uint8_t alert_code;         // fatal alert received (TLS_ERR_ALERT)
    bool open;                  // handshake done, application data flows
    bool peer_closed;

    uint16_t version;
    uint16_t suite;
    uint16_t group;             // key exchange group negotiated
    uint16_t sig_scheme;        // server's handshake signature scheme
    bool alpn_http11;           // the server confirmed http/1.1
    hash_alg hash;

    hash_ctx transcript256;     // both run until the suite picks one
    hash_ctx transcript384;

    tls_cipher rd, wr;
    uint8_t secret_rd[48];      // 1.3 traffic secrets, for KeyUpdate
    uint8_t secret_wr[48];

    tls_cipher pending_rd;      // 1.2: read keys taking effect at the server's ChangeCipherSpec
    bool expect_ccs;

    uint8_t client_random[32];
    uint8_t server_random[32];
    uint8_t session_id[32];

    // Our key shares: X25519 always, a NIST curve after HelloRetryRequest.
    uint8_t x25519_priv[32];
    uint8_t ec_priv[EC_MAX_BYTES];
    uint16_t ec_group;
    uint8_t cookie[512];        // HelloRetryRequest cookie to echo
    size_t cookie_len;
    bool cert_requested;
    uint8_t cert_request_context[255];
    size_t cert_request_context_len;

    // The server's public key, copied out of its certificate.
    x509_key_type key_type;
    ec_curve key_curve;
    uint8_t key_n[512];         // RSA modulus / EC point
    size_t key_n_len;
    uint8_t key_e[16];
    size_t key_e_len;

    // Received records: rx holds raw bytes from the transport; a
    // decrypted record's plaintext is at rx + plain_off.
    uint8_t rx[TLS_RECORD_BUFFER];
    size_t rx_len;
    size_t plain_off;           // application data not yet returned
    size_t plain_len;
    // Handshake messages being assembled across records.
    uint8_t hs[TLS_HANDSHAKE_BUFFER];
    size_t hs_len;
    size_t hs_used;             // the message returned last, dropped on the next read
    // Outgoing record (header + ciphertext).
    uint8_t tx[TLS_RECORD_BUFFER];
} tls_conn;

// Runs the full handshake; false with c->error set if it fails.
bool tls_connect(tls_conn* c, const tls_config* cfg);
// Sends all of data (split into records); len or -1.
int tls_write(tls_conn* c, const uint8_t* data, size_t len);
// > 0 bytes of application data, 0 after the server's close_notify, -1 on error.
int tls_read(tls_conn* c, uint8_t* buf, size_t len);
// Sends close_notify.
void tls_close(tls_conn* c);

const char* tls_error_string(tls_error err);
const char* tls_suite_name(uint16_t suite);

#pragma GCC visibility pop
