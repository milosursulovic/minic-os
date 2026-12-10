#include "runner.h"
#include "../../lib/crypto/aes.h"
#include "../../lib/crypto/chacha20_poly1305.h"
#include "../../lib/crypto/ec.h"
#include "../../lib/crypto/hash.h"
#include "../../lib/crypto/rsa.h"
#include "../../lib/crypto/x25519.h"

#define MAX_TOKENS 10
#define ARENA_BYTES (64 * 1024)  // the longest line in the full set needs ~33KB

// Decoded fields and outputs of the current line; reset per line.
static uint8_t g_arena[ARENA_BYTES];
static size_t g_arena_used;

typedef struct {
    const char* p;
    size_t len;
} token;

typedef struct {
    uint8_t* p;
    size_t len;
} bytes;

static uint8_t* arena_alloc(size_t len) {
    if (len > ARENA_BYTES - g_arena_used) {
        return NULL;
    }
    uint8_t* p = g_arena + g_arena_used;
    g_arena_used += (len + 15) & ~(size_t) 15;
    return p;
}

static int split(const char* line, size_t len, token* toks) {
    int count = 0;
    size_t i = 0;
    while (i < len) {
        while (i < len && line[i] == ' ') {
            i++;
        }
        if (i >= len) {
            break;
        }
        if (count == MAX_TOKENS) {
            return -1;
        }
        toks[count].p = line + i;
        while (i < len && line[i] != ' ') {
            i++;
        }
        toks[count].len = (size_t) (line + i - toks[count].p);
        count++;
    }
    return count;
}

static bool word(token t, const char* s) {
    size_t i = 0;
    for (; s[i]; i++) {
        if (i >= t.len || t.p[i] != s[i]) {
            return false;
        }
    }
    return i == t.len;
}

static int hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// "-" is empty. false on odd length / bad digit / arena full.
static bool hex(token t, bytes* out) {
    if (t.len == 1 && t.p[0] == '-') {
        out->p = arena_alloc(1);
        out->len = 0;
        return out->p != NULL;
    }
    if (t.len % 2) {
        return false;
    }
    out->len = t.len / 2;
    out->p = arena_alloc(out->len + 1);
    if (!out->p) {
        return false;
    }
    for (size_t i = 0; i < out->len; i++) {
        int hi = hex_digit(t.p[2 * i]);
        int lo = hex_digit(t.p[2 * i + 1]);
        if (hi < 0 || lo < 0) {
            return false;
        }
        out->p[i] = (uint8_t) (hi * 16 + lo);
    }
    return true;
}

static bool number(token t, uint32_t* v) {
    *v = 0;
    if (t.len == 0 || t.len > 9) {
        return false;
    }
    for (size_t i = 0; i < t.len; i++) {
        if (t.p[i] < '0' || t.p[i] > '9') {
            return false;
        }
        *v = *v * 10 + (uint32_t) (t.p[i] - '0');
    }
    return true;
}

static hash_alg alg_of(token t) {
    return word(t, "256") ? HASH_SHA256 : word(t, "384") ? HASH_SHA384 : word(t, "512") ? HASH_SHA512 : (hash_alg) 0;
}

static ec_curve curve_of(token t) {
    return word(t, "256") ? EC_P256 : word(t, "384") ? EC_P384 : (ec_curve) 0;
}

static bool same(const uint8_t* a, size_t a_len, const uint8_t* b, size_t b_len) {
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

// Each test returns 1 if the operation succeeded with exactly the listed
// output, 0 if it failed or differed, -1 if the line is malformed.
#define FIELDS(n) \
    if (count != (n)) return -1

static int test_hash(token* t, int count) {
    FIELDS(5);
    hash_alg alg = alg_of(t[2]);
    bytes msg, digest;
    if (!alg || !hex(t[3], &msg) || !hex(t[4], &digest)) return -1;
    uint8_t out[HASH_MAX_LEN];
    hash_once(alg, msg.p, msg.len, out);
    return same(out, hash_len(alg), digest.p, digest.len);
}

static int test_hmac(token* t, int count) {
    FIELDS(6);
    hash_alg alg = alg_of(t[2]);
    bytes key, msg, tag;
    if (!alg || !hex(t[3], &key) || !hex(t[4], &msg) || !hex(t[5], &tag)) return -1;
    uint8_t out[HASH_MAX_LEN];
    hmac_once(alg, key.p, key.len, msg.p, msg.len, out);
    return tag.len <= hash_len(alg) && same(out, tag.len, tag.p, tag.len);
}

static int test_hkdf(token* t, int count) {
    FIELDS(8);
    hash_alg alg = alg_of(t[2]);
    bytes ikm, salt, info, okm;
    uint32_t size;
    if (!alg || !hex(t[3], &ikm) || !hex(t[4], &salt) || !hex(t[5], &info) || !number(t[6], &size) || !hex(t[7], &okm)) {
        return -1;
    }
    uint8_t prk[HASH_MAX_LEN];
    // Sizes past the HKDF limit are refused before anything is written.
    uint8_t* out = arena_alloc((size < 255 * HASH_MAX_LEN ? size : 255 * HASH_MAX_LEN) + 1);
    if (!out) return -1;
    hkdf_extract(alg, salt.p, salt.len, ikm.p, ikm.len, prk);
    if (!hkdf_expand(alg, prk, hash_len(alg), info.p, info.len, out, size)) {
        return 0;
    }
    return same(out, size, okm.p, okm.len);
}

static int test_gcm(token* t, int count, bool valid) {
    FIELDS(8);
    bytes key, iv, aad, msg, ct, tag;
    if (!hex(t[2], &key) || !hex(t[3], &iv) || !hex(t[4], &aad) || !hex(t[5], &msg) || !hex(t[6], &ct) ||
        !hex(t[7], &tag)) {
        return -1;
    }
    uint8_t* pt = arena_alloc(ct.len + 1);
    uint8_t* enc = arena_alloc(msg.len + 1);
    uint8_t enc_tag[16];
    if (!pt || !enc) return -1;
    bool ok = aes_gcm_decrypt(key.p, key.len, iv.p, iv.len, aad.p, aad.len, ct.p, ct.len, tag.p, tag.len, pt) &&
              same(pt, ct.len, msg.p, msg.len);
    if (ok && valid) {
        ok = aes_gcm_encrypt(key.p, key.len, iv.p, iv.len, aad.p, aad.len, msg.p, msg.len, enc, enc_tag, tag.len) &&
             same(enc, msg.len, ct.p, ct.len) && same(enc_tag, tag.len, tag.p, tag.len);
    }
    return ok;
}

static int test_chapoly(token* t, int count, bool valid) {
    FIELDS(8);
    bytes key, iv, aad, msg, ct, tag;
    if (!hex(t[2], &key) || !hex(t[3], &iv) || !hex(t[4], &aad) || !hex(t[5], &msg) || !hex(t[6], &ct) ||
        !hex(t[7], &tag)) {
        return -1;
    }
    if (key.len != 32 || iv.len != 12 || tag.len != 16) {
        return 0;
    }
    uint8_t* pt = arena_alloc(ct.len + 1);
    uint8_t* enc = arena_alloc(msg.len + 1);
    uint8_t enc_tag[16];
    if (!pt || !enc) return -1;
    bool ok = chacha20_poly1305_decrypt(key.p, iv.p, aad.p, aad.len, ct.p, ct.len, tag.p, pt) &&
              same(pt, ct.len, msg.p, msg.len);
    if (ok && valid) {
        chacha20_poly1305_encrypt(key.p, iv.p, aad.p, aad.len, msg.p, msg.len, enc, enc_tag);
        ok = same(enc, msg.len, ct.p, ct.len) && same(enc_tag, 16, tag.p, 16);
    }
    return ok;
}

static int test_poly1305(token* t, int count) {
    FIELDS(5);
    bytes key, msg, tag;
    if (!hex(t[2], &key) || !hex(t[3], &msg) || !hex(t[4], &tag) || key.len != 32) return -1;
    uint8_t out[16];
    poly1305_mac(key.p, msg.p, msg.len, out);
    return same(out, 16, tag.p, tag.len);
}

static int test_x25519(token* t, int count) {
    FIELDS(5);
    bytes priv, pub, shared;
    if (!hex(t[2], &priv) || !hex(t[3], &pub) || !hex(t[4], &shared)) return -1;
    if (priv.len != 32 || pub.len != 32) {
        return 0;
    }
    uint8_t out[32];
    bool nonzero = x25519(out, priv.p, pub.p);
    return nonzero && same(out, 32, shared.p, shared.len);
}

// RFC 7748 5.2: k = u = 9, then repeatedly k, u = X25519(k, u), k.
static int test_x25519_iterated(token* t, int count) {
    FIELDS(4);
    uint32_t n;
    bytes expected;
    if (!number(t[2], &n) || !hex(t[3], &expected)) return -1;
    uint8_t k[32] = {9}, u[32] = {9}, r[32];
    for (uint32_t i = 0; i < n; i++) {
        x25519(r, k, u);
        for (int j = 0; j < 32; j++) {
            u[j] = k[j];
            k[j] = r[j];
        }
    }
    return same(k, 32, expected.p, expected.len);
}

static int test_ecdh(token* t, int count) {
    FIELDS(6);
    ec_curve curve = curve_of(t[2]);
    bytes priv, pub, shared;
    if (!curve || !hex(t[3], &priv) || !hex(t[4], &pub) || !hex(t[5], &shared)) return -1;
    if (priv.len != ec_bytes(curve)) {
        return 0;
    }
    uint8_t out[EC_MAX_BYTES];
    return ec_ecdh(curve, priv.p, pub.p, pub.len, out) && same(out, ec_bytes(curve), shared.p, shared.len);
}

static int test_ecdsa(token* t, int count) {
    FIELDS(7);
    ec_curve curve = curve_of(t[2]);
    hash_alg alg = alg_of(t[3]);
    bytes pub, msg, sig;
    if (!curve || !alg || !hex(t[4], &pub) || !hex(t[5], &msg) || !hex(t[6], &sig)) return -1;
    uint8_t digest[HASH_MAX_LEN], r[EC_MAX_BYTES], s[EC_MAX_BYTES];
    hash_once(alg, msg.p, msg.len, digest);
    return ec_ecdsa_sig_from_der(curve, sig.p, sig.len, r, s) &&
           ec_ecdsa_verify(curve, pub.p, pub.len, digest, hash_len(alg), r, s);
}

static int test_rsa(token* t, int count, bool pss) {
    FIELDS(pss ? 8 : 7);
    int f = pss ? 4 : 3;
    hash_alg alg = alg_of(t[2]);
    uint32_t salt_len = 0;
    bytes n, e, msg, sig;
    if (!alg || (pss && !number(t[3], &salt_len)) || !hex(t[f], &n) || !hex(t[f + 1], &e) || !hex(t[f + 2], &msg) ||
        !hex(t[f + 3], &sig)) {
        return -1;
    }
    uint8_t digest[HASH_MAX_LEN];
    hash_once(alg, msg.p, msg.len, digest);
    if (pss) {
        return rsa_pss_verify(n.p, n.len, e.p, e.len, alg, salt_len, digest, sig.p, sig.len);
    }
    return rsa_pkcs1_verify(n.p, n.len, e.p, e.len, alg, digest, sig.p, sig.len);
}

static int run_line(const char* line, size_t len, char* expect) {
    token t[MAX_TOKENS];
    int count = split(line, len, t);
    if (count < 2 || t[1].len != 1) {
        return -1;
    }
    *expect = t[1].p[0];
    bool valid = *expect == 'v';
    g_arena_used = 0;
    if (word(t[0], "hash")) return test_hash(t, count);
    if (word(t[0], "hmac")) return test_hmac(t, count);
    if (word(t[0], "hkdf")) return test_hkdf(t, count);
    if (word(t[0], "gcm")) return test_gcm(t, count, valid);
    if (word(t[0], "chapoly")) return test_chapoly(t, count, valid);
    if (word(t[0], "poly1305")) return test_poly1305(t, count);
    if (word(t[0], "x25519")) return test_x25519(t, count);
    if (word(t[0], "x25519it")) return test_x25519_iterated(t, count);
    if (word(t[0], "ecdh")) return test_ecdh(t, count);
    if (word(t[0], "ecdsa")) return test_ecdsa(t, count);
    if (word(t[0], "pkcs1")) return test_rsa(t, count, false);
    if (word(t[0], "pss")) return test_rsa(t, count, true);
    return -1;
}

void run_vectors(const char* text, size_t len, runner_result* result, runner_fail_fn on_fail) {
    result->passed = result->failed = result->acceptable = result->malformed = 0;
    result->first_failed_line = 0;
    uint32_t line_no = 0;
    size_t pos = 0;
    while (pos < len) {
        size_t end = pos;
        while (end < len && text[end] != '\n') {
            end++;
        }
        line_no++;
        size_t line_len = end - pos;
        if (line_len > 0 && text[pos + line_len - 1] == '\r') {
            line_len--;
        }
        if (line_len > 0) {
            char expect = 0;
            int r = run_line(text + pos, line_len, &expect);
            bool fail = false;
            if (r < 0 || (expect != 'v' && expect != 'i' && expect != 'a')) {
                result->malformed++;
                fail = true;
            } else if (expect == 'a') {
                result->acceptable++;
            } else if ((expect == 'v') == (r == 1)) {
                result->passed++;
            } else {
                result->failed++;
                fail = true;
            }
            if (fail) {
                if (!result->first_failed_line) {
                    result->first_failed_line = line_no;
                }
                if (on_fail) {
                    on_fail(line_no, text + pos, line_len);
                }
            }
        }
        pos = end + 1;
    }
}
