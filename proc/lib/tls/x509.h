#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../crypto/ec.h"
#include "../crypto/hash.h"

// X.509 v3 certificate parser (RFC 5280). Pointers in x509_cert point
// into the caller's DER buffer, which must outlive the struct.

#pragma GCC visibility push(hidden)

typedef enum {
    X509_KEY_RSA = 1,
    X509_KEY_EC = 2,
} x509_key_type;

typedef enum {
    X509_SIG_UNSUPPORTED = 0,  // parsed, never verifies (SHA-1, unknown)
    X509_SIG_RSA_PKCS1 = 1,
    X509_SIG_RSA_PSS = 2,
    X509_SIG_ECDSA = 3,
} x509_sig_type;

// Key usage bits as RFC 5280 4.2.1.3 numbers them (bit 0 = digitalSignature).
#define X509_KU_DIGITAL_SIGNATURE (1u << 0)
#define X509_KU_KEY_CERT_SIGN (1u << 5)

typedef struct {
    const uint8_t* der;          // the whole certificate
    size_t der_len;
    const uint8_t* tbs;          // tbsCertificate, as signed
    size_t tbs_len;

    x509_sig_type sig_type;
    hash_alg sig_hash;
    size_t pss_salt_len;
    const uint8_t* sig;          // signature bits (BIT STRING contents after the unused-bits byte)
    size_t sig_len;

    const uint8_t* issuer;       // Name, whole DER encoding - compared byte for byte
    size_t issuer_len;
    const uint8_t* subject;
    size_t subject_len;
    int64_t not_before;          // Unix seconds
    int64_t not_after;

    x509_key_type key_type;
    const uint8_t* rsa_n;        // RSA: modulus and exponent magnitudes
    size_t rsa_n_len;
    const uint8_t* rsa_e;
    size_t rsa_e_len;
    ec_curve ec_curve;           // EC: curve and uncompressed point
    const uint8_t* ec_point;
    size_t ec_point_len;

    bool has_basic_constraints;
    bool is_ca;
    int path_len;                // -1 = no limit
    bool has_key_usage;
    uint32_t key_usage;
    bool has_eku;
    bool eku_server_auth;        // serverAuth or anyExtendedKeyUsage listed
    const uint8_t* san;          // SubjectAltName GeneralNames contents, NULL if absent
    size_t san_len;
    const uint8_t* name_constraints;  // NameConstraints contents, NULL if absent
    size_t name_constraints_len;
} x509_cert;

// false on anything malformed, an unsupported public key, or an unknown
// critical extension. An unsupported signature algorithm parses as
// X509_SIG_UNSUPPORTED.
bool x509_parse(const uint8_t* der, size_t len, x509_cert* out);

// Is `sig` over `data` (signature algorithm sig_type/sig_hash/salt) valid
// under the key of `signer`? Used for certificate signatures (data =
// TBS) - TLS handshake signatures go through tls code with their own
// scheme rules.
bool x509_verify_signature(const x509_cert* signer, x509_sig_type sig_type, hash_alg hash, size_t pss_salt,
                           const uint8_t* data, size_t data_len, const uint8_t* sig, size_t sig_len);

// Same Name, byte for byte.
bool x509_name_equal(const uint8_t* a, size_t a_len, const uint8_t* b, size_t b_len);

#pragma GCC visibility pop
