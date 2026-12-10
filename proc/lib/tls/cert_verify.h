#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "x509.h"

// Certificate path validation for a TLS server (RFC 5280 section 6,
// hostname per RFC 6125): build a path from the leaf through the
// server's intermediates to a trusted root, check every signature,
// validity period, CA flag, path length, key usage and name constraint
// on the way, then the leaf's extended key usage and its SubjectAltName
// against the host.

#pragma GCC visibility push(hidden)

typedef enum {
    CERT_OK = 0,
    CERT_ERR_PARSE,             // a certificate didn't parse or uses unsupported algorithms
    CERT_ERR_UNTRUSTED,         // no path to a trusted root (unknown issuer, incomplete chain)
    CERT_ERR_SELF_SIGNED,       // the leaf signs itself and isn't a trusted root
    CERT_ERR_BAD_SIGNATURE,     // the named issuer's key doesn't verify the signature
    CERT_ERR_EXPIRED,
    CERT_ERR_NOT_YET_VALID,
    CERT_ERR_NOT_CA,            // an issuer without basicConstraints cA
    CERT_ERR_PATH_LENGTH,
    CERT_ERR_KEY_USAGE,         // an issuer without keyCertSign
    CERT_ERR_NOT_SERVER_AUTH,   // the leaf's EKU doesn't include serverAuth
    CERT_ERR_HOSTNAME,          // no SubjectAltName matches the host
    CERT_ERR_NAME_CONSTRAINTS,
    CERT_ERR_WEAK_KEY,          // RSA below 2048 bits
    CERT_ERR_UNSUPPORTED_SIGNATURE,  // signed with SHA-1 or another algorithm we don't verify
} cert_error;

#define CERT_MAX_ROOTS 256

// Trust anchors: a buffer of concatenated DER certificates (the
// /ext2/certs/roots.der format). Roots that don't parse (unsupported
// curve, say) are skipped and counted.
typedef struct {
    uint32_t count;
    uint32_t skipped;
    struct {
        const uint8_t* der;
        uint32_t len;
    } entry[CERT_MAX_ROOTS];
} cert_roots;

// cert_roots_add may be called for several buffers (the system roots, a
// test CA); each must outlive roots. false if a buffer isn't a clean
// sequence of DER elements or the table is full.
void cert_roots_init(cert_roots* roots);
bool cert_roots_add(cert_roots* roots, const uint8_t* data, size_t len);

// chain[0] is the leaf, the rest the server's other certificates in any
// order. now is Unix seconds. host is a DNS name or a dotted IPv4
// address.
cert_error cert_verify(const cert_roots* roots, const uint8_t* const* chain, const size_t* chain_len, int count,
                       const char* host, int64_t now, x509_cert* leaf_out);

// RFC 6125 matching of one host against a certificate's SANs.
bool cert_host_matches(const x509_cert* cert, const char* host);

const char* cert_error_string(cert_error err);

#pragma GCC visibility pop
