#include "tls.h"
#include "../crypto/aes.h"
#include "../crypto/chacha20_poly1305.h"
#include "../crypto/crypto_util.h"
#include "../crypto/rsa.h"
#include "../crypto/x25519.h"

// Record content types (RFC 8446 B.1).
#define CT_CHANGE_CIPHER_SPEC 20
#define CT_ALERT 21
#define CT_HANDSHAKE 22
#define CT_APPLICATION_DATA 23

// Handshake message types (RFC 8446 B.3, RFC 5246 7.4).
#define HS_HELLO_REQUEST 0
#define HS_CLIENT_HELLO 1
#define HS_SERVER_HELLO 2
#define HS_NEW_SESSION_TICKET 4
#define HS_ENCRYPTED_EXTENSIONS 8
#define HS_CERTIFICATE 11
#define HS_SERVER_KEY_EXCHANGE 12
#define HS_CERTIFICATE_REQUEST 13
#define HS_SERVER_HELLO_DONE 14
#define HS_CERTIFICATE_VERIFY 15
#define HS_CLIENT_KEY_EXCHANGE 16
#define HS_FINISHED 20
#define HS_KEY_UPDATE 24
#define HS_MESSAGE_HASH 254

#define EXT_SERVER_NAME 0
#define EXT_SUPPORTED_GROUPS 10
#define EXT_EC_POINT_FORMATS 11
#define EXT_SIGNATURE_ALGORITHMS 13
#define EXT_ALPN 16
#define EXT_EXTENDED_MASTER_SECRET 23
#define EXT_SUPPORTED_VERSIONS 43
#define EXT_COOKIE 44
#define EXT_KEY_SHARE 51
#define EXT_RENEGOTIATION_INFO 0xff01

#define GROUP_X25519 0x001d
#define GROUP_P256 0x0017
#define GROUP_P384 0x0018

#define SIG_ECDSA_P256_SHA256 0x0403
#define SIG_ECDSA_P384_SHA384 0x0503
#define SIG_RSA_PKCS1_SHA256 0x0401
#define SIG_RSA_PKCS1_SHA384 0x0501
#define SIG_RSA_PKCS1_SHA512 0x0601
#define SIG_RSA_PSS_SHA256 0x0804
#define SIG_RSA_PSS_SHA384 0x0805
#define SIG_RSA_PSS_SHA512 0x0806

#define AEAD_AES_GCM 1
#define AEAD_CHACHA 2

// Alert descriptions (RFC 8446 6).
#define ALERT_CLOSE_NOTIFY 0
#define ALERT_UNEXPECTED_MESSAGE 10
#define ALERT_BAD_RECORD_MAC 20
#define ALERT_HANDSHAKE_FAILURE 40
#define ALERT_BAD_CERTIFICATE 42
#define ALERT_CERTIFICATE_EXPIRED 45
#define ALERT_ILLEGAL_PARAMETER 47
#define ALERT_UNKNOWN_CA 48
#define ALERT_DECODE_ERROR 50
#define ALERT_DECRYPT_ERROR 51
#define ALERT_PROTOCOL_VERSION 70
#define ALERT_NO_APPLICATION_PROTOCOL 120

// RFC 8446 4.1.3: ServerHello.random of a HelloRetryRequest
// (SHA-256 of "HelloRetryRequest"), and the TLS 1.2 downgrade marker.
static const uint8_t HRR_RANDOM[32] = {
    0xcf, 0x21, 0xad, 0x74, 0xe5, 0x9a, 0x61, 0x11, 0xbe, 0x1d, 0x8c, 0x02, 0x1e, 0x65, 0xb8, 0x91,
    0xc2, 0xa2, 0x11, 0x16, 0x7a, 0xbb, 0x8c, 0x5e, 0x07, 0x9e, 0x09, 0xe2, 0xc8, 0xa8, 0x33, 0x9c,
};
static const uint8_t DOWNGRADE_TLS12[8] = {0x44, 0x4f, 0x57, 0x4e, 0x47, 0x52, 0x44, 0x01};

// Offered cipher suites, preferred first. TLS 1.3 ones only when 1.3 is on.
static const uint16_t SUITES13[] = {0x1301, 0x1302, 0x1303};
static const uint16_t SUITES12[] = {0xc02b, 0xc02f, 0xc02c, 0xc030, 0xcca9, 0xcca8};
static const uint16_t SIG_SCHEMES[] = {SIG_ECDSA_P256_SHA256, SIG_ECDSA_P384_SHA384, SIG_RSA_PSS_SHA256,
                                       SIG_RSA_PSS_SHA384,    SIG_RSA_PSS_SHA512,    SIG_RSA_PKCS1_SHA256,
                                       SIG_RSA_PKCS1_SHA384,  SIG_RSA_PKCS1_SHA512};

typedef struct {
    int aead;
    size_t key_len;
    hash_alg hash;
    bool tls13;
    x509_key_type auth;  // 1.2 suites: the certificate key they need
} suite_info;

static bool suite_lookup(uint16_t suite, suite_info* s) {
    *s = (suite_info){0, 0, HASH_SHA256, false, 0};
    switch (suite) {
        case 0x1301: *s = (suite_info){AEAD_AES_GCM, 16, HASH_SHA256, true, 0}; return true;
        case 0x1302: *s = (suite_info){AEAD_AES_GCM, 32, HASH_SHA384, true, 0}; return true;
        case 0x1303: *s = (suite_info){AEAD_CHACHA, 32, HASH_SHA256, true, 0}; return true;
        case 0xc02b: *s = (suite_info){AEAD_AES_GCM, 16, HASH_SHA256, false, X509_KEY_EC}; return true;
        case 0xc02c: *s = (suite_info){AEAD_AES_GCM, 32, HASH_SHA384, false, X509_KEY_EC}; return true;
        case 0xc02f: *s = (suite_info){AEAD_AES_GCM, 16, HASH_SHA256, false, X509_KEY_RSA}; return true;
        case 0xc030: *s = (suite_info){AEAD_AES_GCM, 32, HASH_SHA384, false, X509_KEY_RSA}; return true;
        case 0xcca9: *s = (suite_info){AEAD_CHACHA, 32, HASH_SHA256, false, X509_KEY_EC}; return true;
        case 0xcca8: *s = (suite_info){AEAD_CHACHA, 32, HASH_SHA256, false, X509_KEY_RSA}; return true;
    }
    return false;
}

// ---------------------------------------------------------------------
// Byte writer / reader for handshake messages.

typedef struct {
    uint8_t* p;
    size_t len;
    size_t cap;
    bool overflow;
} wbuf;

static void put_u8(wbuf* w, uint8_t v) {
    if (w->len < w->cap) {
        w->p[w->len++] = v;
    } else {
        w->overflow = true;
    }
}

static void put_u16(wbuf* w, uint16_t v) {
    put_u8(w, (uint8_t) (v >> 8));
    put_u8(w, (uint8_t) v);
}

static void put_bytes(wbuf* w, const uint8_t* data, size_t len) {
    for (size_t i = 0; i < len; i++) {
        put_u8(w, data[i]);
    }
}

// A length-prefixed vector: open() reserves the prefix, close() fills it.
static size_t open_vec(wbuf* w, int prefix) {
    size_t at = w->len;
    for (int i = 0; i < prefix; i++) {
        put_u8(w, 0);
    }
    return at;
}

static void close_vec(wbuf* w, size_t at, int prefix) {
    if (w->overflow) {
        return;
    }
    size_t len = w->len - at - (size_t) prefix;
    for (int i = prefix - 1; i >= 0; i--) {
        w->p[at + (size_t) i] = (uint8_t) len;
        len >>= 8;
    }
}

typedef struct {
    const uint8_t* p;
    size_t len;
    bool bad;
} rbuf;

static rbuf rbuf_of(const uint8_t* p, size_t len) {
    rbuf r = {p, len, false};
    return r;
}

static const uint8_t* get_bytes(rbuf* r, size_t n) {
    if (r->bad || n > r->len) {
        r->bad = true;
        return NULL;
    }
    const uint8_t* p = r->p;
    r->p += n;
    r->len -= n;
    return p;
}

static uint32_t get_uint(rbuf* r, int n) {
    const uint8_t* p = get_bytes(r, (size_t) n);
    uint32_t v = 0;
    for (int i = 0; p && i < n; i++) {
        v = (v << 8) | p[i];
    }
    return v;
}

static rbuf get_vec(rbuf* r, int prefix) {
    size_t n = get_uint(r, prefix);
    const uint8_t* p = get_bytes(r, n);
    rbuf v = {p, p ? n : 0, p == NULL};
    return v;
}

// ---------------------------------------------------------------------
// Errors and alerts.

static bool fail(tls_conn* c, tls_error e) {
    if (c->error == TLS_OK) {
        c->error = e;
    }
    c->open = false;
    return false;
}

// ---------------------------------------------------------------------
// Transport.

static bool send_all(tls_conn* c, const uint8_t* data, size_t len) {
    while (len > 0) {
        int n = c->cfg.send(c->cfg.io_ctx, data, len);
        if (n <= 0) {
            return fail(c, TLS_ERR_IO);
        }
        data += n;
        len -= (size_t) n;
    }
    return true;
}

// Reads until rx holds `need` bytes - never more, so rx is always
// exactly one record.
static bool fill(tls_conn* c, size_t need) {
    while (c->rx_len < need) {
        int n = c->cfg.recv(c->cfg.io_ctx, c->rx + c->rx_len, need - c->rx_len);
        if (n == 0) {
            c->peer_closed = true;
            return fail(c, TLS_ERR_CLOSED);
        }
        if (n < 0) {
            return fail(c, TLS_ERR_IO);
        }
        c->rx_len += (size_t) n;
    }
    return true;
}

// ---------------------------------------------------------------------
// Record protection.

static void make_nonce(const tls_cipher* k, uint8_t nonce[12]) {
    for (int i = 0; i < 12; i++) {
        nonce[i] = k->iv[i];
    }
    for (int i = 0; i < 8; i++) {
        nonce[4 + i] ^= (uint8_t) (k->seq >> (56 - 8 * i));
    }
}

static bool aead_seal(const tls_cipher* k, const uint8_t nonce[12], const uint8_t* aad, size_t aad_len,
                      const uint8_t* in, size_t len, uint8_t* out) {
    if (k->aead == AEAD_CHACHA) {
        chacha20_poly1305_encrypt(k->key, nonce, aad, aad_len, in, len, out, out + len);
        return true;
    }
    return aes_gcm_encrypt(k->key, k->key_len, nonce, 12, aad, aad_len, in, len, out, out + len, 16);
}

static bool aead_open(const tls_cipher* k, const uint8_t nonce[12], const uint8_t* aad, size_t aad_len,
                      const uint8_t* in, size_t len, uint8_t* out) {
    if (len < 16) {
        return false;
    }
    if (k->aead == AEAD_CHACHA) {
        return chacha20_poly1305_decrypt(k->key, nonce, aad, aad_len, in, len - 16, in + len - 16, out);
    }
    return aes_gcm_decrypt(k->key, k->key_len, nonce, 12, aad, aad_len, in, len - 16, in + len - 16, 16, out);
}

static bool write_record(tls_conn* c, uint8_t type, const uint8_t* data, size_t len) {
    uint8_t* tx = c->tx;
    tls_cipher* k = &c->wr;
    if (!k->aead) {
        tx[0] = type;
        tx[1] = 0x03;
        tx[2] = type == CT_HANDSHAKE && data[0] == HS_CLIENT_HELLO ? 0x01 : 0x03;  // RFC 8446 5.1
        tx[3] = (uint8_t) (len >> 8);
        tx[4] = (uint8_t) len;
        for (size_t i = 0; i < len; i++) {
            tx[5 + i] = data[i];
        }
        return send_all(c, tx, 5 + len);
    }
    uint8_t nonce[12];
    size_t out_len;
    if (c->version == TLS_VERSION_13) {
        // TLSInnerPlaintext: content | real type, sealed under type 23.
        uint8_t* inner = tx + 5;
        for (size_t i = 0; i < len; i++) {
            inner[i] = data[i];
        }
        inner[len] = type;
        out_len = len + 1 + 16;
        tx[0] = CT_APPLICATION_DATA;
        tx[1] = 0x03;
        tx[2] = 0x03;
        tx[3] = (uint8_t) (out_len >> 8);
        tx[4] = (uint8_t) out_len;
        make_nonce(k, nonce);
        aead_seal(k, nonce, tx, 5, inner, len + 1, inner);
    } else {
        // TLS 1.2: additional data = seq | type | version | length.
        uint8_t aad[13];
        store_be64(aad, k->seq);
        aad[8] = type;
        aad[9] = 0x03;
        aad[10] = 0x03;
        aad[11] = (uint8_t) (len >> 8);
        aad[12] = (uint8_t) len;
        size_t explicit_len = k->aead == AEAD_AES_GCM ? 8 : 0;
        uint8_t* ct = tx + 5 + explicit_len;
        for (size_t i = 0; i < len; i++) {
            ct[i] = data[i];
        }
        if (k->aead == AEAD_AES_GCM) {
            // nonce = 4-byte salt | 8-byte explicit part (the sequence number).
            for (int i = 0; i < 4; i++) {
                nonce[i] = k->iv[i];
            }
            store_be64(nonce + 4, k->seq);
            store_be64(tx + 5, k->seq);
        } else {
            make_nonce(k, nonce);
        }
        aead_seal(k, nonce, aad, 13, ct, len, ct);
        out_len = explicit_len + len + 16;
        tx[0] = type;
        tx[1] = 0x03;
        tx[2] = 0x03;
        tx[3] = (uint8_t) (out_len >> 8);
        tx[4] = (uint8_t) out_len;
    }
    k->seq++;
    return send_all(c, tx, 5 + out_len);
}

static void send_alert(tls_conn* c, uint8_t description) {
    uint8_t alert[2] = {description == ALERT_CLOSE_NOTIFY ? 1 : 2, description};
    tls_error saved = c->error;
    write_record(c, CT_ALERT, alert, 2);
    c->error = saved;
}

// Reads one record into rx and removes its protection. On return *type
// is the real content type and the plaintext is at *data.
static bool read_record(tls_conn* c, uint8_t* type, uint8_t** data, size_t* len) {
    c->rx_len = 0;
    if (!fill(c, 5)) {
        return false;
    }
    size_t body = ((size_t) c->rx[3] << 8) | c->rx[4];
    if (body > TLS_RECORD_BUFFER - 5 || c->rx[1] != 0x03) {
        return fail(c, TLS_ERR_DECODE);
    }
    if (!fill(c, 5 + body)) {
        return false;
    }
    *type = c->rx[0];
    uint8_t* payload = c->rx + 5;
    tls_cipher* k = &c->rd;
    // An unprotected ChangeCipherSpec is allowed in TLS 1.3 (middlebox
    // compatibility) and is the switch point in TLS 1.2.
    if (!k->aead || *type == CT_CHANGE_CIPHER_SPEC) {
        if (body > TLS_MAX_PLAINTEXT) {
            return fail(c, TLS_ERR_DECODE);
        }
        *data = payload;
        *len = body;
        return true;
    }
    uint8_t nonce[12];
    if (c->version == TLS_VERSION_13) {
        if (*type != CT_APPLICATION_DATA) {
            return fail(c, TLS_ERR_UNEXPECTED);
        }
        make_nonce(k, nonce);
        if (!aead_open(k, nonce, c->rx, 5, payload, body, payload)) {
            return fail(c, TLS_ERR_RECORD_MAC);
        }
        size_t n = body - 16;
        while (n > 0 && payload[n - 1] == 0) {
            n--;  // padding
        }
        if (n == 0 || n - 1 > TLS_MAX_PLAINTEXT) {
            return fail(c, TLS_ERR_UNEXPECTED);
        }
        *type = payload[n - 1];
        *data = payload;
        *len = n - 1;
    } else {
        size_t explicit_len = k->aead == AEAD_AES_GCM ? 8 : 0;
        if (body < explicit_len + 16) {
            return fail(c, TLS_ERR_RECORD_MAC);
        }
        size_t n = body - explicit_len - 16;
        uint8_t aad[13];
        store_be64(aad, k->seq);
        aad[8] = *type;
        aad[9] = 0x03;
        aad[10] = 0x03;
        aad[11] = (uint8_t) (n >> 8);
        aad[12] = (uint8_t) n;
        if (k->aead == AEAD_AES_GCM) {
            for (int i = 0; i < 4; i++) {
                nonce[i] = k->iv[i];
            }
            for (int i = 0; i < 8; i++) {
                nonce[4 + i] = payload[i];
            }
        } else {
            make_nonce(k, nonce);
        }
        uint8_t* ct = payload + explicit_len;
        if (!aead_open(k, nonce, aad, 13, ct, n + 16, ct)) {
            return fail(c, TLS_ERR_RECORD_MAC);
        }
        if (n > TLS_MAX_PLAINTEXT) {
            return fail(c, TLS_ERR_DECODE);
        }
        *data = ct;
        *len = n;
    }
    k->seq++;
    return true;
}

static bool handle_alert(tls_conn* c, const uint8_t* data, size_t len) {
    if (len != 2) {
        return fail(c, TLS_ERR_DECODE);
    }
    if (data[1] == ALERT_CLOSE_NOTIFY) {
        c->peer_closed = true;
        return fail(c, TLS_ERR_CLOSED);
    }
    c->alert_code = data[1];
    return fail(c, TLS_ERR_ALERT);
}

// ---------------------------------------------------------------------
// Handshake messages.

static void transcript_add(tls_conn* c, const uint8_t* data, size_t len) {
    if (c->hash != HASH_SHA384) {
        hash_update(&c->transcript256, data, len);
    }
    if (c->hash != HASH_SHA256) {
        hash_update(&c->transcript384, data, len);
    }
}

static void transcript_hash(tls_conn* c, uint8_t* out) {
    hash_ctx copy = c->hash == HASH_SHA384 ? c->transcript384 : c->transcript256;
    hash_final(&copy, out);
}

// The next complete handshake message; raw points at its 4-byte header.
// Valid until the following call.
static bool next_handshake(tls_conn* c, uint8_t* type, rbuf* body, const uint8_t** raw, size_t* raw_len) {
    if (c->hs_used) {
        for (size_t i = c->hs_used; i < c->hs_len; i++) {
            c->hs[i - c->hs_used] = c->hs[i];
        }
        c->hs_len -= c->hs_used;
        c->hs_used = 0;
    }
    for (;;) {
        if (c->hs_len >= 4) {
            size_t n = ((size_t) c->hs[1] << 16) | ((size_t) c->hs[2] << 8) | c->hs[3];
            if (4 + n > TLS_HANDSHAKE_BUFFER) {
                return fail(c, TLS_ERR_DECODE);
            }
            if (c->hs_len >= 4 + n) {
                *type = c->hs[0];
                *body = rbuf_of(c->hs + 4, n);
                *raw = c->hs;
                *raw_len = 4 + n;
                c->hs_used = 4 + n;
                return true;
            }
        }
        uint8_t rtype;
        uint8_t* data;
        size_t len;
        if (!read_record(c, &rtype, &data, &len)) {
            return false;
        }
        if (rtype == CT_HANDSHAKE) {
            if (len == 0 || len > TLS_HANDSHAKE_BUFFER - c->hs_len) {
                return fail(c, TLS_ERR_DECODE);
            }
            for (size_t i = 0; i < len; i++) {
                c->hs[c->hs_len + i] = data[i];
            }
            c->hs_len += len;
        } else if (rtype == CT_CHANGE_CIPHER_SPEC) {
            if (len != 1 || data[0] != 1) {
                return fail(c, TLS_ERR_DECODE);
            }
            if (c->version == TLS_VERSION_12 && c->expect_ccs && c->hs_len == 0) {
                c->rd = c->pending_rd;
                c->expect_ccs = false;
            } else if (c->version == TLS_VERSION_12) {
                return fail(c, TLS_ERR_UNEXPECTED);
            }
            // TLS 1.3: ignored (RFC 8446 D.4).
        } else if (rtype == CT_ALERT) {
            return handle_alert(c, data, len);
        } else {
            return fail(c, TLS_ERR_UNEXPECTED);
        }
    }
}

static bool expect_handshake(tls_conn* c, uint8_t want, rbuf* body, const uint8_t** raw, size_t* raw_len) {
    uint8_t type;
    if (!next_handshake(c, &type, body, raw, raw_len)) {
        return false;
    }
    return type == want || fail(c, TLS_ERR_UNEXPECTED);
}

// Wraps a handshake body in its header, adds it to the transcript, sends it.
static bool send_handshake(tls_conn* c, uint8_t type, const uint8_t* body, size_t len) {
    uint8_t msg[2048];
    if (len + 4 > sizeof(msg)) {
        return fail(c, TLS_ERR_DECODE);
    }
    msg[0] = type;
    msg[1] = (uint8_t) (len >> 16);
    msg[2] = (uint8_t) (len >> 8);
    msg[3] = (uint8_t) len;
    for (size_t i = 0; i < len; i++) {
        msg[4 + i] = body[i];
    }
    transcript_add(c, msg, len + 4);
    return write_record(c, CT_HANDSHAKE, msg, len + 4);
}

// ---------------------------------------------------------------------
// Key exchange.

static bool make_ec_key(tls_conn* c, uint16_t group) {
    ec_curve curve = group == GROUP_P256 ? EC_P256 : EC_P384;
    uint8_t pub[1 + 2 * EC_MAX_BYTES];
    for (int tries = 0; tries < 8; tries++) {
        if (!c->cfg.random(c->ec_priv, ec_bytes(curve))) {
            return false;
        }
        if (ec_public_key(curve, c->ec_priv, pub)) {
            c->ec_group = group;
            return true;
        }
    }
    return false;
}

static void public_share(tls_conn* c, uint16_t group, uint8_t* out, size_t* len) {
    if (group == GROUP_X25519) {
        x25519_base(out, c->x25519_priv);
        *len = 32;
    } else {
        ec_curve curve = group == GROUP_P256 ? EC_P256 : EC_P384;
        ec_public_key(curve, c->ec_priv, out);
        *len = 1 + 2 * ec_bytes(curve);
    }
}

static bool shared_secret(tls_conn* c, uint16_t group, const uint8_t* peer, size_t peer_len, uint8_t* out,
                          size_t* len) {
    if (group == GROUP_X25519) {
        *len = 32;
        return peer_len == 32 && x25519(out, c->x25519_priv, peer);
    }
    if (group != c->ec_group) {
        return false;
    }
    ec_curve curve = group == GROUP_P256 ? EC_P256 : EC_P384;
    *len = ec_bytes(curve);
    return ec_ecdh(curve, c->ec_priv, peer, peer_len, out);
}

// ---------------------------------------------------------------------
// ClientHello / ServerHello.

static bool is_ip_literal(const char* host) {
    bool digit = false;
    for (const char* p = host; *p; p++) {
        if ((*p < '0' || *p > '9') && *p != '.') {
            return false;
        }
        digit = true;
    }
    return digit;
}

static bool send_client_hello(tls_conn* c, uint16_t share_group) {
    bool tls13 = c->cfg.max_version >= TLS_VERSION_13;
    uint8_t buf[1600];
    wbuf w = {buf, 0, sizeof(buf), false};
    put_u16(&w, TLS_VERSION_12);
    put_bytes(&w, c->client_random, 32);
    put_u8(&w, 32);
    put_bytes(&w, c->session_id, 32);

    size_t v = open_vec(&w, 2);
    if (tls13) {
        for (size_t i = 0; i < sizeof(SUITES13) / sizeof(SUITES13[0]); i++) {
            put_u16(&w, SUITES13[i]);
        }
    }
    for (size_t i = 0; i < sizeof(SUITES12) / sizeof(SUITES12[0]); i++) {
        put_u16(&w, SUITES12[i]);
    }
    close_vec(&w, v, 2);
    put_u8(&w, 1);
    put_u8(&w, 0);  // null compression only

    size_t exts = open_vec(&w, 2);
    if (!is_ip_literal(c->cfg.host)) {
        put_u16(&w, EXT_SERVER_NAME);
        size_t e = open_vec(&w, 2);
        size_t list = open_vec(&w, 2);
        put_u8(&w, 0);  // host_name
        size_t name = open_vec(&w, 2);
        for (const char* p = c->cfg.host; *p; p++) {
            put_u8(&w, (uint8_t) *p);
        }
        close_vec(&w, name, 2);
        close_vec(&w, list, 2);
        close_vec(&w, e, 2);
    }
    put_u16(&w, EXT_SUPPORTED_GROUPS);
    size_t e = open_vec(&w, 2);
    size_t list = open_vec(&w, 2);
    put_u16(&w, GROUP_X25519);
    put_u16(&w, GROUP_P256);
    put_u16(&w, GROUP_P384);
    close_vec(&w, list, 2);
    close_vec(&w, e, 2);

    put_u16(&w, EXT_EC_POINT_FORMATS);
    put_u16(&w, 2);
    put_u8(&w, 1);
    put_u8(&w, 0);  // uncompressed

    put_u16(&w, EXT_SIGNATURE_ALGORITHMS);
    e = open_vec(&w, 2);
    list = open_vec(&w, 2);
    for (size_t i = 0; i < sizeof(SIG_SCHEMES) / sizeof(SIG_SCHEMES[0]); i++) {
        put_u16(&w, SIG_SCHEMES[i]);
    }
    close_vec(&w, list, 2);
    close_vec(&w, e, 2);

    put_u16(&w, EXT_ALPN);
    e = open_vec(&w, 2);
    list = open_vec(&w, 2);
    put_u8(&w, 8);
    put_bytes(&w, (const uint8_t*) "http/1.1", 8);
    close_vec(&w, list, 2);
    close_vec(&w, e, 2);

    put_u16(&w, EXT_EXTENDED_MASTER_SECRET);
    put_u16(&w, 0);
    put_u16(&w, EXT_RENEGOTIATION_INFO);
    put_u16(&w, 1);
    put_u8(&w, 0);

    if (tls13) {
        put_u16(&w, EXT_SUPPORTED_VERSIONS);
        put_u16(&w, 5);
        put_u8(&w, 4);
        put_u16(&w, TLS_VERSION_13);
        put_u16(&w, TLS_VERSION_12);

        put_u16(&w, EXT_KEY_SHARE);
        e = open_vec(&w, 2);
        list = open_vec(&w, 2);
        uint8_t pub[1 + 2 * EC_MAX_BYTES];
        size_t pub_len;
        public_share(c, share_group, pub, &pub_len);
        put_u16(&w, share_group);
        size_t key = open_vec(&w, 2);
        put_bytes(&w, pub, pub_len);
        close_vec(&w, key, 2);
        close_vec(&w, list, 2);
        close_vec(&w, e, 2);

        if (c->cookie_len) {
            put_u16(&w, EXT_COOKIE);
            e = open_vec(&w, 2);
            size_t ck = open_vec(&w, 2);
            put_bytes(&w, c->cookie, c->cookie_len);
            close_vec(&w, ck, 2);
            close_vec(&w, e, 2);
        }
    }
    close_vec(&w, exts, 2);
    if (w.overflow) {
        return fail(c, TLS_ERR_DECODE);
    }
    return send_handshake(c, HS_CLIENT_HELLO, buf, w.len);
}

typedef struct {
    bool hrr;
    uint16_t version;
    uint16_t suite;
    uint16_t group;
    const uint8_t* key;
    size_t key_len;
    bool ems;
    bool alpn;
} server_hello;

static bool alpn_ok(tls_conn* c, rbuf ext) {
    rbuf list = get_vec(&ext, 2);
    rbuf proto = get_vec(&list, 1);
    if (ext.bad || ext.len || list.bad || list.len || proto.len != 8) {
        return fail(c, TLS_ERR_ALPN);
    }
    const char* want = "http/1.1";
    for (int i = 0; i < 8; i++) {
        if (proto.p[i] != (uint8_t) want[i]) {
            return fail(c, TLS_ERR_ALPN);
        }
    }
    c->alpn_http11 = true;
    return true;
}

static bool parse_server_hello(tls_conn* c, rbuf r, server_hello* sh) {
    sh->hrr = false;
    sh->version = 0;
    sh->group = 0;
    sh->key = NULL;
    sh->ems = false;
    sh->alpn = false;
    uint16_t legacy = (uint16_t) get_uint(&r, 2);
    const uint8_t* random = get_bytes(&r, 32);
    rbuf sid = get_vec(&r, 1);
    sh->suite = (uint16_t) get_uint(&r, 2);
    uint8_t compression = (uint8_t) get_uint(&r, 1);
    if (r.bad || sid.bad || compression != 0 || legacy != TLS_VERSION_12) {
        return fail(c, r.bad ? TLS_ERR_DECODE : TLS_ERR_NEGOTIATION);
    }
    for (int i = 0; i < 32; i++) {
        c->server_random[i] = random[i];
    }
    sh->hrr = ct_equal(random, HRR_RANDOM, 32);
    rbuf exts = {NULL, 0, false};
    if (r.len) {
        exts = get_vec(&r, 2);
        if (exts.bad || r.len) {
            return fail(c, TLS_ERR_DECODE);
        }
    }
    while (exts.len) {
        uint16_t type = (uint16_t) get_uint(&exts, 2);
        rbuf ext = get_vec(&exts, 2);
        if (exts.bad) {
            return fail(c, TLS_ERR_DECODE);
        }
        switch (type) {
            case EXT_SUPPORTED_VERSIONS:
                sh->version = (uint16_t) get_uint(&ext, 2);
                break;
            case EXT_KEY_SHARE:
                sh->group = (uint16_t) get_uint(&ext, 2);
                if (!sh->hrr) {
                    rbuf key = get_vec(&ext, 2);
                    sh->key = key.p;
                    sh->key_len = key.len;
                }
                break;
            case EXT_COOKIE: {
                rbuf ck = get_vec(&ext, 2);
                if (!sh->hrr || ck.len == 0 || ck.len > sizeof(c->cookie)) {
                    return fail(c, TLS_ERR_DECODE);
                }
                for (size_t i = 0; i < ck.len; i++) {
                    c->cookie[i] = ck.p[i];
                }
                c->cookie_len = ck.len;
                break;
            }
            case EXT_ALPN:
                if (!alpn_ok(c, ext)) {
                    return false;
                }
                sh->alpn = true;
                ext.len = 0;
                break;
            case EXT_EXTENDED_MASTER_SECRET:
                sh->ems = true;
                break;
            case EXT_RENEGOTIATION_INFO:
                if (get_uint(&ext, 1) != 0) {
                    return fail(c, TLS_ERR_NEGOTIATION);
                }
                break;
            case EXT_EC_POINT_FORMATS:
            case EXT_SERVER_NAME:
                ext.len = 0;
                break;
            default:
                return fail(c, TLS_ERR_UNEXPECTED);  // nothing we asked for
        }
        if (ext.bad || ext.len) {
            return fail(c, TLS_ERR_DECODE);
        }
    }
    if (sh->version == 0) {
        sh->version = TLS_VERSION_12;
    }
    // TLS 1.3 echoes our legacy_session_id; a 1.2 server picks its own.
    if (sh->version == TLS_VERSION_13 && (sid.len != 32 || !ct_equal(sid.p, c->session_id, 32))) {
        return fail(c, TLS_ERR_NEGOTIATION);
    }
    if (sid.len > 32) {
        return fail(c, TLS_ERR_DECODE);
    }
    if (sh->version == TLS_VERSION_13 ? c->cfg.max_version < TLS_VERSION_13 : sh->version != TLS_VERSION_12) {
        return fail(c, TLS_ERR_NEGOTIATION);
    }
    suite_info si;
    if (!suite_lookup(sh->suite, &si) || si.tls13 != (sh->version == TLS_VERSION_13) ||
        (si.tls13 && c->cfg.max_version < TLS_VERSION_13)) {
        return fail(c, TLS_ERR_NEGOTIATION);
    }
    // RFC 8446 4.1.3: a 1.2 answer to a client offering 1.3 must not
    // carry the downgrade marker.
    if (sh->version == TLS_VERSION_12 && c->cfg.max_version >= TLS_VERSION_13 &&
        ct_equal(c->server_random + 24, DOWNGRADE_TLS12, 7)) {
        return fail(c, TLS_ERR_DOWNGRADE);
    }
    return true;
}

// ---------------------------------------------------------------------
// The server's certificate and signatures.

// Validates the chain and copies the leaf key out of the message buffer.
static bool accept_chain(tls_conn* c, const uint8_t* const* certs, const size_t* lens, int count) {
    if (count == 0) {
        return fail(c, TLS_ERR_CERTIFICATE);
    }
    x509_cert leaf;
    c->cert_error = cert_verify(c->cfg.roots, certs, lens, count, c->cfg.host, c->cfg.now, &leaf);
    if (c->cert_error != CERT_OK) {
        return fail(c, TLS_ERR_CERTIFICATE);
    }
    c->key_type = leaf.key_type;
    if (leaf.key_type == X509_KEY_RSA) {
        if (leaf.rsa_n_len > sizeof(c->key_n) || leaf.rsa_e_len > sizeof(c->key_e)) {
            c->cert_error = CERT_ERR_PARSE;
            return fail(c, TLS_ERR_CERTIFICATE);
        }
        for (size_t i = 0; i < leaf.rsa_n_len; i++) c->key_n[i] = leaf.rsa_n[i];
        for (size_t i = 0; i < leaf.rsa_e_len; i++) c->key_e[i] = leaf.rsa_e[i];
        c->key_n_len = leaf.rsa_n_len;
        c->key_e_len = leaf.rsa_e_len;
    } else {
        c->key_curve = leaf.ec_curve;
        for (size_t i = 0; i < leaf.ec_point_len; i++) c->key_n[i] = leaf.ec_point[i];
        c->key_n_len = leaf.ec_point_len;
    }
    return true;
}

// A handshake signature (TLS 1.3 CertificateVerify, TLS 1.2
// ServerKeyExchange) by the server's key under `scheme`.
static bool verify_scheme(tls_conn* c, uint16_t scheme, const uint8_t* data, size_t len, const uint8_t* sig,
                          size_t sig_len) {
    hash_alg h;
    uint8_t digest[HASH_MAX_LEN];
    c->sig_scheme = scheme;
    switch (scheme) {
        case SIG_ECDSA_P256_SHA256:
        case SIG_ECDSA_P384_SHA384: {
            ec_curve curve = scheme == SIG_ECDSA_P256_SHA256 ? EC_P256 : EC_P384;
            // TLS 1.3 binds the curve to the scheme; TLS 1.2 lets the
            // certificate's curve rule (RFC 8422 5.10), with the scheme's hash.
            if (c->key_type != X509_KEY_EC || (c->version == TLS_VERSION_13 && c->key_curve != curve)) {
                return false;
            }
            h = scheme == SIG_ECDSA_P256_SHA256 ? HASH_SHA256 : HASH_SHA384;
            hash_once(h, data, len, digest);
            uint8_t r[EC_MAX_BYTES], s[EC_MAX_BYTES];
            return ec_ecdsa_sig_from_der(c->key_curve, sig, sig_len, r, s) &&
                   ec_ecdsa_verify(c->key_curve, c->key_n, c->key_n_len, digest, hash_len(h), r, s);
        }
        case SIG_RSA_PSS_SHA256:
        case SIG_RSA_PSS_SHA384:
        case SIG_RSA_PSS_SHA512:
            h = scheme == SIG_RSA_PSS_SHA256 ? HASH_SHA256 : scheme == SIG_RSA_PSS_SHA384 ? HASH_SHA384 : HASH_SHA512;
            hash_once(h, data, len, digest);
            return c->key_type == X509_KEY_RSA &&
                   rsa_pss_verify(c->key_n, c->key_n_len, c->key_e, c->key_e_len, h, hash_len(h), digest, sig, sig_len);
        case SIG_RSA_PKCS1_SHA256:
        case SIG_RSA_PKCS1_SHA384:
        case SIG_RSA_PKCS1_SHA512:
            if (c->version == TLS_VERSION_13) {
                return false;  // RFC 8446 4.2.3: not for TLS 1.3 handshakes
            }
            h = scheme == SIG_RSA_PKCS1_SHA256 ? HASH_SHA256 : scheme == SIG_RSA_PKCS1_SHA384 ? HASH_SHA384 : HASH_SHA512;
            hash_once(h, data, len, digest);
            return c->key_type == X509_KEY_RSA &&
                   rsa_pkcs1_verify(c->key_n, c->key_n_len, c->key_e, c->key_e_len, h, digest, sig, sig_len);
    }
    return false;
}

// ---------------------------------------------------------------------
// TLS 1.3 (RFC 8446 7.1).

static void expand_label(hash_alg h, const uint8_t* secret, const char* label, const uint8_t* ctx, size_t ctx_len,
                         uint8_t* out, size_t len) {
    uint8_t info[2 + 1 + 6 + 32 + 1 + HASH_MAX_LEN];
    wbuf w = {info, 0, sizeof(info), false};
    put_u16(&w, (uint16_t) len);
    size_t l = open_vec(&w, 1);
    put_bytes(&w, (const uint8_t*) "tls13 ", 6);
    for (const char* p = label; *p; p++) {
        put_u8(&w, (uint8_t) *p);
    }
    close_vec(&w, l, 1);
    put_u8(&w, (uint8_t) ctx_len);
    put_bytes(&w, ctx, ctx_len);
    hkdf_expand(h, secret, hash_len(h), info, w.len, out, len);
}

static void set_keys13(tls_conn* c, tls_cipher* k, const uint8_t* secret) {
    suite_info si;
    suite_lookup(c->suite, &si);
    k->aead = si.aead;
    k->key_len = si.key_len;
    expand_label(c->hash, secret, "key", NULL, 0, k->key, si.key_len);
    expand_label(c->hash, secret, "iv", NULL, 0, k->iv, 12);
    k->seq = 0;
}

static void finished_mac(tls_conn* c, const uint8_t* base_secret, const uint8_t* th, uint8_t* out) {
    size_t hl = hash_len(c->hash);
    uint8_t key[HASH_MAX_LEN];
    expand_label(c->hash, base_secret, "finished", NULL, 0, key, hl);
    hmac_once(c->hash, key, hl, th, hl, out);
    secure_zero(key, sizeof(key));
}

// HelloRetryRequest (RFC 8446 4.1.4): the transcript restarts from a
// message_hash of the first ClientHello.
static bool retry_hello(tls_conn* c, const server_hello* sh, const uint8_t* raw, size_t raw_len) {
    if (sh->version != TLS_VERSION_13 || (sh->group != GROUP_P256 && sh->group != GROUP_P384)) {
        return fail(c, TLS_ERR_NEGOTIATION);
    }
    size_t hl = hash_len(c->hash);
    uint8_t ch1[HASH_MAX_LEN];
    transcript_hash(c, ch1);
    hash_init(c->hash == HASH_SHA384 ? &c->transcript384 : &c->transcript256, c->hash);
    uint8_t synthetic[4] = {HS_MESSAGE_HASH, 0, 0, (uint8_t) hl};
    transcript_add(c, synthetic, 4);
    transcript_add(c, ch1, hl);
    transcript_add(c, raw, raw_len);
    if (!make_ec_key(c, sh->group)) {
        return fail(c, TLS_ERR_IO);
    }
    return send_client_hello(c, sh->group);
}

static bool handshake13(tls_conn* c, const server_hello* sh) {
    size_t hl = hash_len(c->hash);
    uint8_t shared[EC_MAX_BYTES];
    size_t shared_len;
    if (!sh->key || sh->group == 0 || !shared_secret(c, sh->group, sh->key, sh->key_len, shared, &shared_len)) {
        return fail(c, TLS_ERR_NEGOTIATION);
    }
    c->group = sh->group;

    uint8_t zeros[HASH_MAX_LEN] = {0};
    uint8_t empty_hash[HASH_MAX_LEN], secret[HASH_MAX_LEN], derived[HASH_MAX_LEN], hs_secret[HASH_MAX_LEN];
    uint8_t c_hs[HASH_MAX_LEN], s_hs[HASH_MAX_LEN], th[HASH_MAX_LEN];
    hash_once(c->hash, NULL, 0, empty_hash);
    hkdf_extract(c->hash, NULL, 0, zeros, hl, secret);  // early secret
    expand_label(c->hash, secret, "derived", empty_hash, hl, derived, hl);
    hkdf_extract(c->hash, derived, hl, shared, shared_len, hs_secret);
    secure_zero(shared, sizeof(shared));
    transcript_hash(c, th);
    expand_label(c->hash, hs_secret, "c hs traffic", th, hl, c_hs, hl);
    expand_label(c->hash, hs_secret, "s hs traffic", th, hl, s_hs, hl);
    set_keys13(c, &c->rd, s_hs);

    uint8_t type;
    rbuf body;
    const uint8_t* raw;
    size_t raw_len;

    // EncryptedExtensions.
    if (!expect_handshake(c, HS_ENCRYPTED_EXTENSIONS, &body, &raw, &raw_len)) {
        return false;
    }
    rbuf exts = get_vec(&body, 2);
    if (body.bad || body.len || exts.bad) {
        return fail(c, TLS_ERR_DECODE);
    }
    while (exts.len) {
        uint16_t etype = (uint16_t) get_uint(&exts, 2);
        rbuf ext = get_vec(&exts, 2);
        if (exts.bad) {
            return fail(c, TLS_ERR_DECODE);
        }
        if (etype == EXT_ALPN && !alpn_ok(c, ext)) {
            return false;
        }
    }
    transcript_add(c, raw, raw_len);

    // CertificateRequest (optional), Certificate.
    if (!next_handshake(c, &type, &body, &raw, &raw_len)) {
        return false;
    }
    if (type == HS_CERTIFICATE_REQUEST) {
        rbuf ctx = get_vec(&body, 1);
        if (ctx.bad || ctx.len > sizeof(c->cert_request_context)) {
            return fail(c, TLS_ERR_DECODE);
        }
        for (size_t i = 0; i < ctx.len; i++) {
            c->cert_request_context[i] = ctx.p[i];
        }
        c->cert_request_context_len = ctx.len;
        c->cert_requested = true;
        transcript_add(c, raw, raw_len);
        if (!next_handshake(c, &type, &body, &raw, &raw_len)) {
            return false;
        }
    }
    if (type != HS_CERTIFICATE) {
        return fail(c, TLS_ERR_UNEXPECTED);
    }
    rbuf ctx = get_vec(&body, 1);
    rbuf list = get_vec(&body, 3);
    if (ctx.bad || ctx.len || list.bad || body.len) {
        return fail(c, TLS_ERR_DECODE);
    }
    const uint8_t* certs[TLS_MAX_CHAIN];
    size_t lens[TLS_MAX_CHAIN];
    int count = 0;
    while (list.len) {
        rbuf cert = get_vec(&list, 3);
        get_vec(&list, 2);  // per-certificate extensions (OCSP, SCT): not used
        if (list.bad || cert.len == 0) {
            return fail(c, TLS_ERR_DECODE);
        }
        if (count < TLS_MAX_CHAIN) {
            certs[count] = cert.p;
            lens[count] = cert.len;
            count++;
        }
    }
    if (!accept_chain(c, certs, lens, count)) {
        return false;
    }
    transcript_add(c, raw, raw_len);

    // CertificateVerify over the transcript so far (RFC 8446 4.4.3).
    if (!expect_handshake(c, HS_CERTIFICATE_VERIFY, &body, &raw, &raw_len)) {
        return false;
    }
    uint16_t scheme = (uint16_t) get_uint(&body, 2);
    rbuf sig = get_vec(&body, 2);
    if (body.bad || body.len || sig.bad) {
        return fail(c, TLS_ERR_DECODE);
    }
    uint8_t content[64 + 34 + HASH_MAX_LEN];
    for (int i = 0; i < 64; i++) {
        content[i] = 0x20;
    }
    const char* label = "TLS 1.3, server CertificateVerify";
    for (int i = 0; i < 33; i++) {
        content[64 + i] = (uint8_t) label[i];
    }
    content[97] = 0;
    transcript_hash(c, content + 98);
    if (!verify_scheme(c, scheme, content, 98 + hl, sig.p, sig.len)) {
        return fail(c, TLS_ERR_SIGNATURE);
    }
    transcript_add(c, raw, raw_len);

    // Server Finished.
    if (!expect_handshake(c, HS_FINISHED, &body, &raw, &raw_len)) {
        return false;
    }
    uint8_t expected[HASH_MAX_LEN];
    transcript_hash(c, th);
    finished_mac(c, s_hs, th, expected);
    if (body.len != hl || !ct_equal(body.p, expected, hl)) {
        return fail(c, TLS_ERR_FINISHED);
    }
    transcript_add(c, raw, raw_len);

    // Application secrets from the transcript through the server Finished.
    uint8_t master[HASH_MAX_LEN];
    transcript_hash(c, th);
    expand_label(c->hash, hs_secret, "derived", empty_hash, hl, derived, hl);
    hkdf_extract(c->hash, derived, hl, zeros, hl, master);
    expand_label(c->hash, master, "c ap traffic", th, hl, c->secret_wr, hl);
    expand_label(c->hash, master, "s ap traffic", th, hl, c->secret_rd, hl);

    // Our flight: a compatibility ChangeCipherSpec, an empty Certificate
    // if asked, Finished.
    uint8_t ccs = 1;
    if (!write_record(c, CT_CHANGE_CIPHER_SPEC, &ccs, 1)) {
        return false;
    }
    set_keys13(c, &c->wr, c_hs);
    if (c->cert_requested) {
        uint8_t msg[1 + 255 + 3];
        size_t n = 0;
        msg[n++] = (uint8_t) c->cert_request_context_len;
        for (size_t i = 0; i < c->cert_request_context_len; i++) {
            msg[n++] = c->cert_request_context[i];
        }
        msg[n++] = 0;
        msg[n++] = 0;
        msg[n++] = 0;
        if (!send_handshake(c, HS_CERTIFICATE, msg, n)) {
            return false;
        }
    }
    uint8_t fin[HASH_MAX_LEN];
    transcript_hash(c, th);
    finished_mac(c, c_hs, th, fin);
    if (!send_handshake(c, HS_FINISHED, fin, hl)) {
        return false;
    }
    set_keys13(c, &c->rd, c->secret_rd);
    set_keys13(c, &c->wr, c->secret_wr);
    secure_zero(hs_secret, sizeof(hs_secret));
    secure_zero(c_hs, sizeof(c_hs));
    secure_zero(s_hs, sizeof(s_hs));
    secure_zero(master, sizeof(master));
    return true;
}

// ---------------------------------------------------------------------
// TLS 1.2 (RFC 5246, RFC 8422, RFC 7627).

// P_hash-based PRF (RFC 5246 5) with the suite's hash.
static void prf12(hash_alg h, const uint8_t* secret, size_t secret_len, const char* label, const uint8_t* seed1,
                  size_t seed1_len, const uint8_t* seed2, size_t seed2_len, uint8_t* out, size_t len) {
    size_t hl = hash_len(h);
    size_t label_len = 0;
    while (label[label_len]) {
        label_len++;
    }
    uint8_t a[HASH_MAX_LEN];
    hmac_ctx m;
    hmac_init(&m, h, secret, secret_len);  // A(1) = HMAC(secret, label | seed)
    hmac_update(&m, (const uint8_t*) label, label_len);
    hmac_update(&m, seed1, seed1_len);
    hmac_update(&m, seed2, seed2_len);
    hmac_final(&m, a);
    size_t done = 0;
    while (done < len) {
        uint8_t block[HASH_MAX_LEN];
        hmac_init(&m, h, secret, secret_len);
        hmac_update(&m, a, hl);
        hmac_update(&m, (const uint8_t*) label, label_len);
        hmac_update(&m, seed1, seed1_len);
        hmac_update(&m, seed2, seed2_len);
        hmac_final(&m, block);
        size_t take = len - done < hl ? len - done : hl;
        for (size_t i = 0; i < take; i++) {
            out[done + i] = block[i];
        }
        done += take;
        hmac_once(h, secret, secret_len, a, hl, a);  // A(i+1)
    }
    secure_zero(a, sizeof(a));
}

static bool handshake12(tls_conn* c, const server_hello* sh) {
    suite_info si;
    suite_lookup(c->suite, &si);
    uint8_t type;
    rbuf body;
    const uint8_t* raw;
    size_t raw_len;

    // Certificate.
    if (!expect_handshake(c, HS_CERTIFICATE, &body, &raw, &raw_len)) {
        return false;
    }
    rbuf list = get_vec(&body, 3);
    if (list.bad || body.len) {
        return fail(c, TLS_ERR_DECODE);
    }
    const uint8_t* certs[TLS_MAX_CHAIN];
    size_t lens[TLS_MAX_CHAIN];
    int count = 0;
    while (list.len) {
        rbuf cert = get_vec(&list, 3);
        if (list.bad || cert.len == 0) {
            return fail(c, TLS_ERR_DECODE);
        }
        if (count < TLS_MAX_CHAIN) {
            certs[count] = cert.p;
            lens[count] = cert.len;
            count++;
        }
    }
    if (!accept_chain(c, certs, lens, count)) {
        return false;
    }
    if (c->key_type != si.auth) {
        return fail(c, TLS_ERR_NEGOTIATION);
    }
    transcript_add(c, raw, raw_len);

    // ServerKeyExchange: named curve and point, signed with randoms.
    if (!expect_handshake(c, HS_SERVER_KEY_EXCHANGE, &body, &raw, &raw_len)) {
        return false;
    }
    const uint8_t* params = body.p;
    uint8_t curve_type = (uint8_t) get_uint(&body, 1);
    uint16_t group = (uint16_t) get_uint(&body, 2);
    rbuf point = get_vec(&body, 1);
    size_t params_len = (size_t) (body.p - params);
    uint16_t scheme = (uint16_t) get_uint(&body, 2);
    rbuf sig = get_vec(&body, 2);
    if (body.bad || point.bad || sig.bad || body.len || curve_type != 3) {
        return fail(c, TLS_ERR_DECODE);
    }
    if (group != GROUP_X25519 && group != GROUP_P256 && group != GROUP_P384) {
        return fail(c, TLS_ERR_NEGOTIATION);
    }
    uint8_t signed_data[64 + 4 + 1 + 2 * EC_MAX_BYTES];
    if (params_len > sizeof(signed_data) - 64) {
        return fail(c, TLS_ERR_DECODE);
    }
    for (int i = 0; i < 32; i++) {
        signed_data[i] = c->client_random[i];
        signed_data[32 + i] = c->server_random[i];
    }
    for (size_t i = 0; i < params_len; i++) {
        signed_data[64 + i] = params[i];
    }
    if (!verify_scheme(c, scheme, signed_data, 64 + params_len, sig.p, sig.len)) {
        return fail(c, TLS_ERR_SIGNATURE);
    }
    if (group != GROUP_X25519 && !make_ec_key(c, group)) {
        return fail(c, TLS_ERR_IO);
    }
    uint8_t pms[EC_MAX_BYTES];
    size_t pms_len;
    if (!shared_secret(c, group, point.p, point.len, pms, &pms_len)) {
        return fail(c, TLS_ERR_NEGOTIATION);
    }
    c->group = group;
    transcript_add(c, raw, raw_len);

    // CertificateRequest (optional), ServerHelloDone.
    if (!next_handshake(c, &type, &body, &raw, &raw_len)) {
        return false;
    }
    if (type == HS_CERTIFICATE_REQUEST) {
        c->cert_requested = true;
        transcript_add(c, raw, raw_len);
        if (!next_handshake(c, &type, &body, &raw, &raw_len)) {
            return false;
        }
    }
    if (type != HS_SERVER_HELLO_DONE || body.len) {
        return fail(c, TLS_ERR_UNEXPECTED);
    }
    transcript_add(c, raw, raw_len);

    // Client flight.
    if (c->cert_requested) {
        uint8_t empty[3] = {0, 0, 0};
        if (!send_handshake(c, HS_CERTIFICATE, empty, 3)) {
            return false;
        }
    }
    uint8_t cke[1 + 1 + 2 * EC_MAX_BYTES];
    size_t pub_len;
    public_share(c, group, cke + 1, &pub_len);
    cke[0] = (uint8_t) pub_len;
    if (!send_handshake(c, HS_CLIENT_KEY_EXCHANGE, cke, 1 + pub_len)) {
        return false;
    }

    uint8_t master[48];
    if (sh->ems) {
        uint8_t session_hash[HASH_MAX_LEN];
        transcript_hash(c, session_hash);
        prf12(c->hash, pms, pms_len, "extended master secret", session_hash, hash_len(c->hash), NULL, 0, master, 48);
    } else {
        prf12(c->hash, pms, pms_len, "master secret", c->client_random, 32, c->server_random, 32, master, 48);
    }
    secure_zero(pms, sizeof(pms));

    // key_block: client key, server key, client IV, server IV (no MAC keys).
    size_t iv_len = si.aead == AEAD_AES_GCM ? 4 : 12;
    uint8_t block[2 * 32 + 2 * 12];
    prf12(c->hash, master, 48, "key expansion", c->server_random, 32, c->client_random, 32, block,
          2 * si.key_len + 2 * iv_len);
    tls_cipher cw = {si.aead, {0}, si.key_len, {0}, 0}, sw = {si.aead, {0}, si.key_len, {0}, 0};
    for (size_t i = 0; i < si.key_len; i++) {
        cw.key[i] = block[i];
        sw.key[i] = block[si.key_len + i];
    }
    for (size_t i = 0; i < iv_len; i++) {
        cw.iv[i] = block[2 * si.key_len + i];
        sw.iv[i] = block[2 * si.key_len + iv_len + i];
    }
    secure_zero(block, sizeof(block));

    uint8_t ccs = 1;
    if (!write_record(c, CT_CHANGE_CIPHER_SPEC, &ccs, 1)) {
        return false;
    }
    c->wr = cw;
    uint8_t th[HASH_MAX_LEN], verify[12];
    transcript_hash(c, th);
    prf12(c->hash, master, 48, "client finished", th, hash_len(c->hash), NULL, 0, verify, 12);
    if (!send_handshake(c, HS_FINISHED, verify, 12)) {
        return false;
    }

    // The server's ChangeCipherSpec switches reading to sw (next_handshake).
    c->pending_rd = sw;
    c->expect_ccs = true;
    transcript_hash(c, th);
    if (!expect_handshake(c, HS_FINISHED, &body, &raw, &raw_len)) {
        return false;
    }
    if (c->expect_ccs) {
        return fail(c, TLS_ERR_UNEXPECTED);  // Finished arrived unencrypted
    }
    prf12(c->hash, master, 48, "server finished", th, hash_len(c->hash), NULL, 0, verify, 12);
    secure_zero(master, sizeof(master));
    if (body.len != 12 || !ct_equal(body.p, verify, 12)) {
        return fail(c, TLS_ERR_FINISHED);
    }
    return true;
}

// ---------------------------------------------------------------------

static uint8_t alert_for(const tls_conn* c) {
    switch (c->error) {
        case TLS_ERR_DECODE: return ALERT_DECODE_ERROR;
        case TLS_ERR_UNEXPECTED: return ALERT_UNEXPECTED_MESSAGE;
        case TLS_ERR_NEGOTIATION: return ALERT_HANDSHAKE_FAILURE;
        case TLS_ERR_SIGNATURE:
        case TLS_ERR_FINISHED: return ALERT_DECRYPT_ERROR;
        case TLS_ERR_RECORD_MAC: return ALERT_BAD_RECORD_MAC;
        case TLS_ERR_DOWNGRADE: return ALERT_ILLEGAL_PARAMETER;
        case TLS_ERR_ALPN: return ALERT_NO_APPLICATION_PROTOCOL;
        case TLS_ERR_CERTIFICATE:
            if (c->cert_error == CERT_ERR_EXPIRED || c->cert_error == CERT_ERR_NOT_YET_VALID) {
                return ALERT_CERTIFICATE_EXPIRED;
            }
            if (c->cert_error == CERT_ERR_UNTRUSTED || c->cert_error == CERT_ERR_SELF_SIGNED) {
                return ALERT_UNKNOWN_CA;
            }
            return ALERT_BAD_CERTIFICATE;
        default: return 0;
    }
}

bool tls_connect(tls_conn* c, const tls_config* cfg) {
    c->cfg = *cfg;
    if (c->cfg.max_version == 0) {
        c->cfg.max_version = TLS_VERSION_13;
    }
    c->error = TLS_OK;
    c->cert_error = CERT_OK;
    c->alert_code = 0;
    c->open = false;
    c->peer_closed = false;
    c->version = 0;
    c->suite = 0;
    c->group = 0;
    c->sig_scheme = 0;
    c->alpn_http11 = false;
    c->hash = (hash_alg) 0;
    c->rd.aead = 0;
    c->wr.aead = 0;
    c->expect_ccs = false;
    c->rx_len = 0;
    c->plain_len = 0;
    c->hs_len = 0;
    c->hs_used = 0;
    c->cookie_len = 0;
    c->cert_requested = false;
    c->ec_group = 0;
    hash_init(&c->transcript256, HASH_SHA256);
    hash_init(&c->transcript384, HASH_SHA384);

    if (!c->cfg.random(c->client_random, 32) || !c->cfg.random(c->session_id, 32) ||
        !c->cfg.random(c->x25519_priv, 32)) {
        return fail(c, TLS_ERR_IO);
    }
    bool ok = send_client_hello(c, GROUP_X25519);

    uint8_t type;
    rbuf body;
    const uint8_t* raw;
    size_t raw_len;
    server_hello sh;
    ok = ok && expect_handshake(c, HS_SERVER_HELLO, &body, &raw, &raw_len) && parse_server_hello(c, body, &sh);
    if (ok) {
        suite_info si;
        suite_lookup(sh.suite, &si);
        c->hash = si.hash;
        c->suite = sh.suite;
        c->version = sh.version;
        if (sh.hrr) {
            uint16_t first_suite = sh.suite;
            ok = retry_hello(c, &sh, raw, raw_len) && expect_handshake(c, HS_SERVER_HELLO, &body, &raw, &raw_len) &&
                 parse_server_hello(c, body, &sh);
            if (ok && (sh.hrr || sh.suite != first_suite || sh.version != TLS_VERSION_13)) {
                ok = fail(c, TLS_ERR_NEGOTIATION);
            }
        }
    }
    if (ok) {
        transcript_add(c, raw, raw_len);
        if (c->version == TLS_VERSION_12 && sh.alpn) {
            c->alpn_http11 = true;
        }
        ok = c->version == TLS_VERSION_13 ? handshake13(c, &sh) : handshake12(c, &sh);
    }
    (void) type;
    if (!ok) {
        uint8_t alert = alert_for(c);
        if (alert && c->error != TLS_ERR_IO && !c->peer_closed) {
            send_alert(c, alert);
        }
        return false;
    }
    c->open = true;
    c->hs_len = 0;
    c->hs_used = 0;
    return true;
}

int tls_write(tls_conn* c, const uint8_t* data, size_t len) {
    if (!c->open) {
        fail(c, TLS_ERR_STATE);
        return -1;
    }
    size_t done = 0;
    while (done < len) {
        size_t n = len - done < TLS_MAX_PLAINTEXT ? len - done : TLS_MAX_PLAINTEXT;
        if (!write_record(c, CT_APPLICATION_DATA, data + done, n)) {
            return -1;
        }
        done += n;
    }
    return (int) len;
}

// TLS 1.3 post-handshake messages: tickets are dropped (no resumption),
// KeyUpdate rolls the keys (RFC 8446 4.6.3).
static bool post_handshake(tls_conn* c, const uint8_t* data, size_t len) {
    if (c->version != TLS_VERSION_13) {
        return true;  // 1.2 HelloRequest: renegotiation isn't supported, ignore it
    }
    if (len > TLS_HANDSHAKE_BUFFER - c->hs_len) {
        return fail(c, TLS_ERR_DECODE);
    }
    for (size_t i = 0; i < len; i++) {
        c->hs[c->hs_len + i] = data[i];
    }
    c->hs_len += len;
    size_t hl = hash_len(c->hash);
    while (c->hs_len >= 4) {
        size_t n = ((size_t) c->hs[1] << 16) | ((size_t) c->hs[2] << 8) | c->hs[3];
        if (c->hs_len < 4 + n) {
            break;
        }
        if (c->hs[0] == HS_KEY_UPDATE) {
            if (n != 1 || c->hs[4] > 1) {
                return fail(c, TLS_ERR_DECODE);
            }
            bool requested = c->hs[4] == 1;
            expand_label(c->hash, c->secret_rd, "traffic upd", NULL, 0, c->secret_rd, hl);
            set_keys13(c, &c->rd, c->secret_rd);
            if (requested) {
                uint8_t msg[5] = {HS_KEY_UPDATE, 0, 0, 1, 0};
                if (!write_record(c, CT_HANDSHAKE, msg, 5)) {
                    return false;
                }
                expand_label(c->hash, c->secret_wr, "traffic upd", NULL, 0, c->secret_wr, hl);
                set_keys13(c, &c->wr, c->secret_wr);
            }
        } else if (c->hs[0] != HS_NEW_SESSION_TICKET) {
            return fail(c, TLS_ERR_UNEXPECTED);
        }
        for (size_t i = 4 + n; i < c->hs_len; i++) {
            c->hs[i - 4 - n] = c->hs[i];
        }
        c->hs_len -= 4 + n;
    }
    return true;
}

int tls_read(tls_conn* c, uint8_t* buf, size_t len) {
    if (c->peer_closed && c->plain_len == 0) {
        return 0;
    }
    if (!c->open) {
        fail(c, TLS_ERR_STATE);
        return -1;
    }
    while (c->plain_len == 0) {
        uint8_t type;
        uint8_t* data;
        size_t n;
        if (!read_record(c, &type, &data, &n)) {
            if (c->error == TLS_ERR_CLOSED) {
                return 0;  // transport closed without close_notify: treat as end
            }
            return -1;
        }
        if (type == CT_APPLICATION_DATA) {
            c->plain_off = (size_t) (data - c->rx);
            c->plain_len = n;
        } else if (type == CT_HANDSHAKE) {
            if (!post_handshake(c, data, n)) {
                return -1;
            }
        } else if (type == CT_ALERT) {
            handle_alert(c, data, n);
            return c->error == TLS_ERR_CLOSED ? 0 : -1;
        } else {
            fail(c, TLS_ERR_UNEXPECTED);
            return -1;
        }
    }
    size_t take = len < c->plain_len ? len : c->plain_len;
    for (size_t i = 0; i < take; i++) {
        buf[i] = c->rx[c->plain_off + i];
    }
    c->plain_off += take;
    c->plain_len -= take;
    return (int) take;
}

void tls_close(tls_conn* c) {
    if (c->open) {
        send_alert(c, ALERT_CLOSE_NOTIFY);
        c->open = false;
    }
}

const char* tls_error_string(tls_error err) {
    switch (err) {
        case TLS_OK: return "ok";
        case TLS_ERR_IO: return "connection failed or timed out";
        case TLS_ERR_CLOSED: return "server closed the connection";
        case TLS_ERR_DECODE: return "malformed message from the server";
        case TLS_ERR_UNEXPECTED: return "unexpected message from the server";
        case TLS_ERR_ALERT: return "server sent a fatal alert";
        case TLS_ERR_NEGOTIATION: return "no common protocol version, cipher or key exchange";
        case TLS_ERR_CERTIFICATE: return "certificate rejected";
        case TLS_ERR_SIGNATURE: return "server's handshake signature is invalid";
        case TLS_ERR_FINISHED: return "server's Finished message is invalid";
        case TLS_ERR_RECORD_MAC: return "record failed to decrypt";
        case TLS_ERR_DOWNGRADE: return "downgrade to TLS 1.2 detected";
        case TLS_ERR_ALPN: return "server chose an unoffered protocol";
        case TLS_ERR_STATE: return "connection not open";
    }
    return "unknown error";
}

const char* tls_suite_name(uint16_t suite) {
    switch (suite) {
        case 0x1301: return "TLS_AES_128_GCM_SHA256";
        case 0x1302: return "TLS_AES_256_GCM_SHA384";
        case 0x1303: return "TLS_CHACHA20_POLY1305_SHA256";
        case 0xc02b: return "ECDHE-ECDSA-AES128-GCM-SHA256";
        case 0xc02c: return "ECDHE-ECDSA-AES256-GCM-SHA384";
        case 0xc02f: return "ECDHE-RSA-AES128-GCM-SHA256";
        case 0xc030: return "ECDHE-RSA-AES256-GCM-SHA384";
        case 0xcca9: return "ECDHE-ECDSA-CHACHA20-POLY1305";
        case 0xcca8: return "ECDHE-RSA-CHACHA20-POLY1305";
    }
    return "?";
}
