#include "x509.h"
#include "asn1.h"
#include "../crypto/rsa.h"

// Object identifiers (DER contents).
static const uint8_t OID_RSA_ENCRYPTION[] = {0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01, 0x01};
static const uint8_t OID_SHA256_RSA[] = {0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01, 0x0b};
static const uint8_t OID_SHA384_RSA[] = {0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01, 0x0c};
static const uint8_t OID_SHA512_RSA[] = {0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01, 0x0d};
static const uint8_t OID_RSASSA_PSS[] = {0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01, 0x0a};
static const uint8_t OID_MGF1[] = {0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01, 0x08};
static const uint8_t OID_EC_PUBLIC_KEY[] = {0x2a, 0x86, 0x48, 0xce, 0x3d, 0x02, 0x01};
static const uint8_t OID_P256[] = {0x2a, 0x86, 0x48, 0xce, 0x3d, 0x03, 0x01, 0x07};
static const uint8_t OID_P384[] = {0x2b, 0x81, 0x04, 0x00, 0x22};
static const uint8_t OID_ECDSA_SHA256[] = {0x2a, 0x86, 0x48, 0xce, 0x3d, 0x04, 0x03, 0x02};
static const uint8_t OID_ECDSA_SHA384[] = {0x2a, 0x86, 0x48, 0xce, 0x3d, 0x04, 0x03, 0x03};
static const uint8_t OID_ECDSA_SHA512[] = {0x2a, 0x86, 0x48, 0xce, 0x3d, 0x04, 0x03, 0x04};
static const uint8_t OID_SHA256[] = {0x60, 0x86, 0x48, 0x01, 0x65, 0x03, 0x04, 0x02, 0x01};
static const uint8_t OID_SHA384[] = {0x60, 0x86, 0x48, 0x01, 0x65, 0x03, 0x04, 0x02, 0x02};
static const uint8_t OID_SHA512[] = {0x60, 0x86, 0x48, 0x01, 0x65, 0x03, 0x04, 0x02, 0x03};
static const uint8_t OID_BASIC_CONSTRAINTS[] = {0x55, 0x1d, 0x13};
static const uint8_t OID_KEY_USAGE[] = {0x55, 0x1d, 0x0f};
static const uint8_t OID_SUBJECT_ALT_NAME[] = {0x55, 0x1d, 0x11};
static const uint8_t OID_EXT_KEY_USAGE[] = {0x55, 0x1d, 0x25};
static const uint8_t OID_NAME_CONSTRAINTS[] = {0x55, 0x1d, 0x1e};
static const uint8_t OID_EKU_SERVER_AUTH[] = {0x2b, 0x06, 0x01, 0x05, 0x05, 0x07, 0x03, 0x01};
static const uint8_t OID_EKU_ANY[] = {0x55, 0x1d, 0x25, 0x00};

static hash_alg hash_from_oid(const der_item* oid) {
    if (DER_OID_IS(oid, OID_SHA256)) return HASH_SHA256;
    if (DER_OID_IS(oid, OID_SHA384)) return HASH_SHA384;
    if (DER_OID_IS(oid, OID_SHA512)) return HASH_SHA512;
    return (hash_alg) 0;
}

// AlgorithmIdentifier of a hash: OID, optionally followed by NULL.
static hash_alg hash_alg_id(der_reader* r) {
    der_item seq, oid, null;
    if (!der_expect(r, ASN1_SEQUENCE, &seq)) {
        return (hash_alg) 0;
    }
    der_reader in = der_contents(&seq);
    bool present;
    if (!der_expect(&in, ASN1_OID, &oid) || !der_optional(&in, ASN1_NULL, &null, &present) || !der_empty(&in) ||
        (present && null.len != 0)) {
        return (hash_alg) 0;
    }
    return hash_from_oid(&oid);
}

// RSASSA-PSS-params (RFC 4055 3.1). SHA-1 defaults are refused.
static bool pss_params(der_reader* r, hash_alg* hash, size_t* salt) {
    der_item seq, item;
    bool present;
    if (!der_expect(r, ASN1_SEQUENCE, &seq)) {
        return false;
    }
    der_reader in = der_contents(&seq);
    if (!der_optional(&in, ASN1_CONTEXT(0), &item, &present) || !present) {
        return false;
    }
    der_reader h = der_contents(&item);
    *hash = hash_alg_id(&h);
    if (!*hash || !der_empty(&h)) {
        return false;
    }
    if (!der_optional(&in, ASN1_CONTEXT(1), &item, &present) || !present) {
        return false;
    }
    der_reader m = der_contents(&item);
    der_item mgf_seq, mgf_oid;
    if (!der_expect(&m, ASN1_SEQUENCE, &mgf_seq) || !der_empty(&m)) {
        return false;
    }
    der_reader mi = der_contents(&mgf_seq);
    if (!der_expect(&mi, ASN1_OID, &mgf_oid) || !DER_OID_IS(&mgf_oid, OID_MGF1) || hash_alg_id(&mi) != *hash ||
        !der_empty(&mi)) {
        return false;
    }
    *salt = 20;
    if (!der_optional(&in, ASN1_CONTEXT(2), &item, &present)) {
        return false;
    }
    if (present) {
        der_reader s = der_contents(&item);
        der_item n;
        const uint8_t* v;
        size_t len;
        if (!der_expect(&s, ASN1_INTEGER, &n) || !der_unsigned(&n, &v, &len) || len > 2 || !der_empty(&s)) {
            return false;
        }
        *salt = len == 1 ? v[0] : (size_t) ((v[0] << 8) | v[1]);
    }
    if (!der_optional(&in, ASN1_CONTEXT(3), &item, &present)) {
        return false;
    }
    if (present) {
        der_reader t = der_contents(&item);
        der_item n;
        if (!der_expect(&t, ASN1_INTEGER, &n) || n.len != 1 || n.body[0] != 1) {
            return false;
        }
    }
    return der_empty(&in);
}

// signatureAlgorithm -> (type, hash, salt).
static bool signature_alg(const der_item* alg_seq, x509_sig_type* type, hash_alg* hash, size_t* salt) {
    der_reader in = der_contents(alg_seq);
    der_item oid, null;
    bool present;
    if (!der_expect(&in, ASN1_OID, &oid)) {
        return false;
    }
    *salt = 0;
    if (DER_OID_IS(&oid, OID_SHA256_RSA) || DER_OID_IS(&oid, OID_SHA384_RSA) || DER_OID_IS(&oid, OID_SHA512_RSA)) {
        *type = X509_SIG_RSA_PKCS1;
        *hash = DER_OID_IS(&oid, OID_SHA256_RSA) ? HASH_SHA256 : DER_OID_IS(&oid, OID_SHA384_RSA) ? HASH_SHA384 : HASH_SHA512;
        // RFC 4055 says NULL parameters; some encoders omit them.
        return der_optional(&in, ASN1_NULL, &null, &present) && (!present || null.len == 0) && der_empty(&in);
    }
    if (DER_OID_IS(&oid, OID_ECDSA_SHA256) || DER_OID_IS(&oid, OID_ECDSA_SHA384) || DER_OID_IS(&oid, OID_ECDSA_SHA512)) {
        *type = X509_SIG_ECDSA;
        *hash = DER_OID_IS(&oid, OID_ECDSA_SHA256) ? HASH_SHA256 : DER_OID_IS(&oid, OID_ECDSA_SHA384) ? HASH_SHA384 : HASH_SHA512;
        return der_empty(&in);  // RFC 5758: parameters absent
    }
    if (DER_OID_IS(&oid, OID_RSASSA_PSS)) {
        *type = X509_SIG_RSA_PSS;
        return pss_params(&in, hash, salt) && der_empty(&in);
    }
    // Anything else (SHA-1, P-521...) parses, but no signature made with
    // it verifies. Trust anchors often carry an old self-signature that
    // nobody checks.
    *type = X509_SIG_UNSUPPORTED;
    *hash = (hash_alg) 0;
    return true;
}

static bool subject_public_key(const der_item* spki, x509_cert* c) {
    der_reader in = der_contents(spki);
    der_item alg, bits, oid, param;
    if (!der_expect(&in, ASN1_SEQUENCE, &alg) || !der_expect(&in, ASN1_BIT_STRING, &bits) || !der_empty(&in) ||
        bits.len < 2 || bits.body[0] != 0) {
        return false;
    }
    der_reader a = der_contents(&alg);
    if (!der_expect(&a, ASN1_OID, &oid) || !der_next(&a, &param) || !der_empty(&a)) {
        return false;
    }
    const uint8_t* key = bits.body + 1;
    size_t key_len = bits.len - 1;
    if (DER_OID_IS(&oid, OID_RSA_ENCRYPTION)) {
        if (param.tag != ASN1_NULL || param.len != 0) {
            return false;
        }
        der_reader k = der_init(key, key_len);
        der_item seq, n, e;
        if (!der_expect(&k, ASN1_SEQUENCE, &seq) || !der_empty(&k)) {
            return false;
        }
        der_reader r = der_contents(&seq);
        if (!der_expect(&r, ASN1_INTEGER, &n) || !der_expect(&r, ASN1_INTEGER, &e) || !der_empty(&r) ||
            !der_unsigned(&n, &c->rsa_n, &c->rsa_n_len) || !der_unsigned(&e, &c->rsa_e, &c->rsa_e_len)) {
            return false;
        }
        c->key_type = X509_KEY_RSA;
        return true;
    }
    if (DER_OID_IS(&oid, OID_EC_PUBLIC_KEY)) {
        if (DER_OID_IS(&param, OID_P256)) {
            c->ec_curve = EC_P256;
        } else if (DER_OID_IS(&param, OID_P384)) {
            c->ec_curve = EC_P384;
        } else {
            return false;
        }
        if (key_len != 1 + 2 * ec_bytes(c->ec_curve) || key[0] != 0x04) {
            return false;
        }
        c->key_type = X509_KEY_EC;
        c->ec_point = key;
        c->ec_point_len = key_len;
        return true;
    }
    return false;
}

static bool ext_basic_constraints(der_reader* v, x509_cert* c) {
    der_item seq, item;
    bool present;
    if (!der_expect(v, ASN1_SEQUENCE, &seq)) {
        return false;
    }
    der_reader in = der_contents(&seq);
    c->has_basic_constraints = true;
    c->is_ca = false;
    c->path_len = -1;
    if (!der_optional(&in, ASN1_BOOLEAN, &item, &present)) {
        return false;
    }
    if (present) {
        if (item.len != 1 || (item.body[0] != 0xff && item.body[0] != 0)) {
            return false;
        }
        c->is_ca = item.body[0] == 0xff;
    }
    if (!der_optional(&in, ASN1_INTEGER, &item, &present)) {
        return false;
    }
    if (present) {
        const uint8_t* val;
        size_t len;
        if (!der_unsigned(&item, &val, &len) || len > 1) {
            return false;
        }
        c->path_len = val[0];
    }
    return der_empty(&in);
}

static bool ext_key_usage(der_reader* v, x509_cert* c) {
    der_item bits;
    if (!der_expect(v, ASN1_BIT_STRING, &bits) || bits.len < 2 || bits.body[0] > 7) {
        return false;
    }
    c->has_key_usage = true;
    c->key_usage = 0;
    for (size_t i = 0; i < (bits.len - 1) * 8 && i < 32; i++) {
        if (bits.body[1 + i / 8] & (0x80 >> (i % 8))) {
            c->key_usage |= 1u << i;
        }
    }
    return true;
}

static bool ext_eku(der_reader* v, x509_cert* c) {
    der_item seq, oid;
    if (!der_expect(v, ASN1_SEQUENCE, &seq) || seq.len == 0) {
        return false;
    }
    c->has_eku = true;
    der_reader in = der_contents(&seq);
    while (!der_empty(&in)) {
        if (!der_expect(&in, ASN1_OID, &oid)) {
            return false;
        }
        if (DER_OID_IS(&oid, OID_EKU_SERVER_AUTH) || DER_OID_IS(&oid, OID_EKU_ANY)) {
            c->eku_server_auth = true;
        }
    }
    return true;
}

static bool extensions(const der_item* ext_wrapper, x509_cert* c) {
    der_reader w = der_contents(ext_wrapper);
    der_item list;
    if (!der_expect(&w, ASN1_SEQUENCE, &list) || !der_empty(&w) || list.len == 0) {
        return false;
    }
    der_reader in = der_contents(&list);
    while (!der_empty(&in)) {
        der_item ext, oid, crit, value;
        bool critical = false, present;
        if (!der_expect(&in, ASN1_SEQUENCE, &ext)) {
            return false;
        }
        der_reader e = der_contents(&ext);
        if (!der_expect(&e, ASN1_OID, &oid) || !der_optional(&e, ASN1_BOOLEAN, &crit, &present)) {
            return false;
        }
        if (present) {
            if (crit.len != 1 || (crit.body[0] != 0xff && crit.body[0] != 0)) {
                return false;
            }
            critical = crit.body[0] == 0xff;
        }
        if (!der_expect(&e, ASN1_OCTET_STRING, &value) || !der_empty(&e)) {
            return false;
        }
        der_reader v = der_contents(&value);
        bool ok;
        if (DER_OID_IS(&oid, OID_BASIC_CONSTRAINTS)) {
            ok = ext_basic_constraints(&v, c);
        } else if (DER_OID_IS(&oid, OID_KEY_USAGE)) {
            ok = ext_key_usage(&v, c);
        } else if (DER_OID_IS(&oid, OID_EXT_KEY_USAGE)) {
            ok = ext_eku(&v, c);
        } else if (DER_OID_IS(&oid, OID_SUBJECT_ALT_NAME)) {
            der_item names;
            ok = der_expect(&v, ASN1_SEQUENCE, &names);
            c->san = names.body;
            c->san_len = names.len;
        } else if (DER_OID_IS(&oid, OID_NAME_CONSTRAINTS)) {
            der_item nc;
            ok = der_expect(&v, ASN1_SEQUENCE, &nc);
            c->name_constraints = nc.body;
            c->name_constraints_len = nc.len;
        } else {
            // Unknown: fine unless the issuer said it must be understood
            // (RFC 5280 4.2).
            if (critical) {
                return false;
            }
            continue;
        }
        if (!ok || !der_empty(&v)) {
            return false;
        }
    }
    return true;
}

bool x509_parse(const uint8_t* der, size_t len, x509_cert* c) {
    uint8_t* zero = (uint8_t*) c;
    for (size_t i = 0; i < sizeof(*c); i++) {
        zero[i] = 0;
    }
    c->path_len = -1;

    der_reader top = der_init(der, len);
    der_item cert, tbs, sig_alg, sig_bits;
    if (!der_expect(&top, ASN1_SEQUENCE, &cert) || !der_empty(&top)) {
        return false;
    }
    c->der = cert.raw;
    c->der_len = cert.raw_len;
    der_reader in = der_contents(&cert);
    if (!der_expect(&in, ASN1_SEQUENCE, &tbs) || !der_expect(&in, ASN1_SEQUENCE, &sig_alg) ||
        !der_expect(&in, ASN1_BIT_STRING, &sig_bits) || !der_empty(&in)) {
        return false;
    }
    c->tbs = tbs.raw;
    c->tbs_len = tbs.raw_len;
    if (!signature_alg(&sig_alg, &c->sig_type, &c->sig_hash, &c->pss_salt_len) || sig_bits.len < 2 ||
        sig_bits.body[0] != 0) {
        return false;
    }
    c->sig = sig_bits.body + 1;
    c->sig_len = sig_bits.len - 1;

    der_reader t = der_contents(&tbs);
    der_item version, serial, inner_alg, issuer, validity, subject, spki, item;
    bool present;
    int v = 0;
    if (!der_optional(&t, ASN1_CONTEXT(0), &version, &present)) {
        return false;
    }
    if (present) {
        der_reader vr = der_contents(&version);
        der_item n;
        if (!der_expect(&vr, ASN1_INTEGER, &n) || n.len != 1 || !der_empty(&vr)) {
            return false;
        }
        v = n.body[0];
    }
    if (v != 0 && v != 2) {
        return false;  // v1 or v3 only
    }
    if (!der_expect(&t, ASN1_INTEGER, &serial) || !der_expect(&t, ASN1_SEQUENCE, &inner_alg) ||
        !der_expect(&t, ASN1_SEQUENCE, &issuer) || !der_expect(&t, ASN1_SEQUENCE, &validity) ||
        !der_expect(&t, ASN1_SEQUENCE, &subject) || !der_expect(&t, ASN1_SEQUENCE, &spki)) {
        return false;
    }
    // The signed algorithm must be the one outside the signature.
    if (inner_alg.raw_len != sig_alg.raw_len) {
        return false;
    }
    for (size_t i = 0; i < inner_alg.raw_len; i++) {
        if (inner_alg.raw[i] != sig_alg.raw[i]) {
            return false;
        }
    }
    c->issuer = issuer.raw;
    c->issuer_len = issuer.raw_len;
    c->subject = subject.raw;
    c->subject_len = subject.raw_len;

    der_reader val = der_contents(&validity);
    der_item nb, na;
    if (!der_next(&val, &nb) || !der_next(&val, &na) || !der_empty(&val) || !der_time(&nb, &c->not_before) ||
        !der_time(&na, &c->not_after)) {
        return false;
    }
    if (!subject_public_key(&spki, c)) {
        return false;
    }

    // issuerUniqueID [1] and subjectUniqueID [2] (implicit, primitive).
    if (!der_optional(&t, ASN1_CONTEXT_PRIMITIVE(1), &item, &present) ||
        !der_optional(&t, ASN1_CONTEXT_PRIMITIVE(2), &item, &present)) {
        return false;
    }
    if (!der_optional(&t, ASN1_CONTEXT(3), &item, &present)) {
        return false;
    }
    if (present && (v != 2 || !extensions(&item, c))) {
        return false;
    }
    return der_empty(&t);
}

bool x509_verify_signature(const x509_cert* signer, x509_sig_type sig_type, hash_alg hash, size_t pss_salt,
                           const uint8_t* data, size_t data_len, const uint8_t* sig, size_t sig_len) {
    if (sig_type == X509_SIG_UNSUPPORTED) {
        return false;
    }
    uint8_t digest[HASH_MAX_LEN];
    hash_once(hash, data, data_len, digest);
    if (sig_type == X509_SIG_ECDSA) {
        uint8_t r[EC_MAX_BYTES], s[EC_MAX_BYTES];
        return signer->key_type == X509_KEY_EC && ec_ecdsa_sig_from_der(signer->ec_curve, sig, sig_len, r, s) &&
               ec_ecdsa_verify(signer->ec_curve, signer->ec_point, signer->ec_point_len, digest, hash_len(hash), r, s);
    }
    if (signer->key_type != X509_KEY_RSA) {
        return false;
    }
    if (sig_type == X509_SIG_RSA_PSS) {
        return rsa_pss_verify(signer->rsa_n, signer->rsa_n_len, signer->rsa_e, signer->rsa_e_len, hash, pss_salt,
                              digest, sig, sig_len);
    }
    return rsa_pkcs1_verify(signer->rsa_n, signer->rsa_n_len, signer->rsa_e, signer->rsa_e_len, hash, digest, sig,
                            sig_len);
}

bool x509_name_equal(const uint8_t* a, size_t a_len, const uint8_t* b, size_t b_len) {
    if (a_len != b_len) {
        return false;
    }
    for (size_t i = 0; i < a_len; i++) {
        if (a[i] != b[i]) {
            return false;
        }
    }
    return true;
}
