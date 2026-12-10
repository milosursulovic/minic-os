#include "cert_verify.h"
#include "asn1.h"

#define MAX_CHAIN 8   // certificates from the server we look at
#define MAX_DEPTH 6   // intermediates between leaf and root

void cert_roots_init(cert_roots* roots) {
    roots->count = 0;
    roots->skipped = 0;
}

bool cert_roots_add(cert_roots* roots, const uint8_t* data, size_t len) {
    der_reader r = der_init(data, len);
    while (!der_empty(&r)) {
        der_item item;
        if (!der_expect(&r, ASN1_SEQUENCE, &item)) {
            return false;
        }
        x509_cert c;
        if (!x509_parse(item.raw, item.raw_len, &c)) {
            roots->skipped++;
            continue;
        }
        if (roots->count == CERT_MAX_ROOTS) {
            return false;
        }
        roots->entry[roots->count].der = item.raw;
        roots->entry[roots->count].len = (uint32_t) item.raw_len;
        roots->count++;
    }
    return true;
}

static char lower(char c) {
    return c >= 'A' && c <= 'Z' ? (char) (c + 32) : c;
}

static size_t str_len(const char* s) {
    size_t n = 0;
    while (s[n]) {
        n++;
    }
    return n;
}

// Case-insensitive equality of a and b[0..b_len).
static bool name_eq(const char* a, size_t a_len, const uint8_t* b, size_t b_len) {
    if (a_len != b_len) {
        return false;
    }
    for (size_t i = 0; i < a_len; i++) {
        if (lower(a[i]) != lower((char) b[i])) {
            return false;
        }
    }
    return true;
}

// Dotted-quad IPv4 -> 4 bytes; false for anything else (DNS names).
static bool parse_ipv4(const char* s, size_t len, uint8_t out[4]) {
    int part = 0;
    uint32_t value = 0;
    size_t digits = 0;
    for (size_t i = 0; i <= len; i++) {
        if (i == len || s[i] == '.') {
            if (digits == 0 || value > 255 || part > 3) {
                return false;
            }
            out[part++] = (uint8_t) value;
            value = 0;
            digits = 0;
        } else if (s[i] >= '0' && s[i] <= '9' && digits < 3) {
            value = value * 10 + (uint32_t) (s[i] - '0');
            digits++;
        } else {
            return false;
        }
    }
    return part == 4;
}

// One dNSName pattern against the host: exact, or "*.rest" standing for
// exactly one whole leftmost label (RFC 6125 6.4.3). The pattern after
// the wildcard needs at least two labels, so "*.com" matches nothing.
static bool dns_matches(const uint8_t* pattern, size_t p_len, const char* host, size_t h_len) {
    if (p_len >= 2 && pattern[0] == '*' && pattern[1] == '.') {
        const uint8_t* rest = pattern + 1;  // ".example.com"
        size_t rest_len = p_len - 1;
        bool inner_dot = false;
        for (size_t i = 1; i < rest_len; i++) {
            inner_dot |= rest[i] == '.';
        }
        size_t first = 0;
        while (first < h_len && host[first] != '.') {
            first++;
        }
        return inner_dot && first > 0 && first < h_len && name_eq(host + first, h_len - first, rest, rest_len);
    }
    for (size_t i = 0; i < p_len; i++) {
        if (pattern[i] == '*') {
            return false;  // wildcards anywhere else aren't supported
        }
    }
    return name_eq(host, h_len, pattern, p_len);
}

bool cert_host_matches(const x509_cert* cert, const char* host) {
    size_t h_len = str_len(host);
    if (h_len > 0 && host[h_len - 1] == '.') {
        h_len--;
    }
    if (h_len == 0 || !cert->san) {
        return false;  // no CommonName fallback (RFC 6125 6.4.4 for SAN-bearing certs; browsers dropped it)
    }
    uint8_t ip[4];
    bool is_ip = parse_ipv4(host, h_len, ip);
    der_reader r = der_init(cert->san, cert->san_len);
    while (!der_empty(&r)) {
        der_item name;
        if (!der_next(&r, &name)) {
            return false;
        }
        if (is_ip && name.tag == ASN1_CONTEXT_PRIMITIVE(7) && name.len == 4 && name.body[0] == ip[0] &&
            name.body[1] == ip[1] && name.body[2] == ip[2] && name.body[3] == ip[3]) {
            return true;
        }
        if (!is_ip && name.tag == ASN1_CONTEXT_PRIMITIVE(2) && dns_matches(name.body, name.len, host, h_len)) {
            return true;
        }
    }
    return false;
}

// Is the DNS name inside the subtree `base` (RFC 5280 4.2.1.10: base
// itself or anything ending in "." + base; a leading-dot base means
// subdomains only)?
static bool dns_in_subtree(const uint8_t* name, size_t n_len, const uint8_t* base, size_t b_len) {
    if (b_len == 0) {
        return true;
    }
    if (n_len < b_len) {
        return false;
    }
    const char* tail = (const char*) name + (n_len - b_len);
    if (!name_eq(tail, b_len, base, b_len)) {
        return false;
    }
    return n_len == b_len ? base[0] != '.' : base[0] == '.' || name[n_len - b_len - 1] == '.';
}

static bool ip_in_subtree(const uint8_t* ip, size_t ip_len, const uint8_t* base, size_t b_len) {
    if (ip_len != 4 || b_len != 8) {
        return false;
    }
    for (int i = 0; i < 4; i++) {
        if ((ip[i] & base[4 + i]) != (base[i] & base[4 + i])) {
            return false;
        }
    }
    return true;
}

// One name of the leaf (tag + bytes) against one GeneralSubtrees list.
// *applies says whether the list had any subtree of the name's type.
static bool in_subtrees(const uint8_t* list, size_t len, uint8_t tag, const uint8_t* name, size_t n_len, bool* applies,
                        bool* ok) {
    *applies = false;
    der_reader r = der_init(list, len);
    while (!der_empty(&r)) {
        der_item subtree, base;
        if (!der_expect(&r, ASN1_SEQUENCE, &subtree)) {
            *ok = false;
            return false;
        }
        der_reader s = der_contents(&subtree);
        if (!der_next(&s, &base)) {
            *ok = false;
            return false;
        }
        if (base.tag != tag) {
            continue;
        }
        *applies = true;
        bool in = tag == ASN1_CONTEXT_PRIMITIVE(2) ? dns_in_subtree(name, n_len, base.body, base.len)
                                                    : ip_in_subtree(name, n_len, base.body, base.len);
        if (in) {
            return true;
        }
    }
    return false;
}

// The leaf's DNS and IP SANs against one CA's NameConstraints. Only
// dNSName and iPAddress subtrees are enforced.
static bool name_constraints_ok(const x509_cert* ca, const x509_cert* leaf) {
    der_reader nc = der_init(ca->name_constraints, ca->name_constraints_len);
    const uint8_t *permitted = NULL, *excluded = NULL;
    size_t permitted_len = 0, excluded_len = 0;
    der_item item;
    bool present;
    if (!der_optional(&nc, ASN1_CONTEXT(0), &item, &present)) {
        return false;
    }
    if (present) {
        permitted = item.body;
        permitted_len = item.len;
    }
    if (!der_optional(&nc, ASN1_CONTEXT(1), &item, &present)) {
        return false;
    }
    if (present) {
        excluded = item.body;
        excluded_len = item.len;
    }
    if (!der_empty(&nc) || !leaf->san) {
        return der_empty(&nc);
    }
    der_reader names = der_init(leaf->san, leaf->san_len);
    while (!der_empty(&names)) {
        der_item name;
        if (!der_next(&names, &name)) {
            return false;
        }
        if (name.tag != ASN1_CONTEXT_PRIMITIVE(2) && name.tag != ASN1_CONTEXT_PRIMITIVE(7)) {
            continue;
        }
        bool applies, ok = true;
        if (excluded && in_subtrees(excluded, excluded_len, name.tag, name.body, name.len, &applies, &ok)) {
            return false;
        }
        if (!ok) {
            return false;
        }
        if (permitted) {
            bool in = in_subtrees(permitted, permitted_len, name.tag, name.body, name.len, &applies, &ok);
            if (!ok || (applies && !in)) {
                return false;
            }
        }
    }
    return true;
}

static bool rsa_too_small(const x509_cert* c) {
    return c->key_type == X509_KEY_RSA && c->rsa_n_len < 256;  // < 2048 bits
}

// Every check on a complete path leaf..root that doesn't involve
// signatures (those were checked while building it).
static cert_error check_path(const x509_cert* path, int len, const char* host, int64_t now) {
    for (int i = 0; i < len; i++) {
        if (now < path[i].not_before) {
            return CERT_ERR_NOT_YET_VALID;
        }
        if (now > path[i].not_after) {
            return CERT_ERR_EXPIRED;
        }
        if (rsa_too_small(&path[i])) {
            return CERT_ERR_WEAK_KEY;
        }
    }
    for (int i = 1; i < len; i++) {
        const x509_cert* ca = &path[i];
        bool anchor = i == len - 1;
        // A v1 trust anchor has no extensions at all: trusted as is.
        if (!(anchor && !ca->has_basic_constraints)) {
            if (!ca->has_basic_constraints || !ca->is_ca) {
                return CERT_ERR_NOT_CA;
            }
            // Intermediates below this one (the leaf doesn't count).
            if (ca->path_len >= 0 && i - 1 > ca->path_len) {
                return CERT_ERR_PATH_LENGTH;
            }
            if (ca->has_key_usage && !(ca->key_usage & X509_KU_KEY_CERT_SIGN)) {
                return CERT_ERR_KEY_USAGE;
            }
        }
        if (ca->name_constraints && !name_constraints_ok(ca, &path[0])) {
            return CERT_ERR_NAME_CONSTRAINTS;
        }
    }
    const x509_cert* leaf = &path[0];
    if (leaf->has_eku && !leaf->eku_server_auth) {
        return CERT_ERR_NOT_SERVER_AUTH;
    }
    if (leaf->has_key_usage && !(leaf->key_usage & X509_KU_DIGITAL_SIGNATURE)) {
        return CERT_ERR_KEY_USAGE;
    }
    if (!cert_host_matches(leaf, host)) {
        return CERT_ERR_HOSTNAME;
    }
    return CERT_OK;
}

typedef struct {
    const cert_roots* roots;
    x509_cert inter[MAX_CHAIN];
    int inter_count;
    bool used[MAX_CHAIN];
    x509_cert path[MAX_DEPTH + 2];
    const char* host;
    int64_t now;
    bool name_matched;       // some issuer had the right name...
    bool signature_failed;   // ...but its key didn't verify
    bool unsupported_sig;    // ...or the signature uses an algorithm we refuse
    cert_error path_error;   // first complete path's failure
} search;

static bool issued_by(search* s, const x509_cert* child, const x509_cert* issuer) {
    if (!x509_name_equal(child->issuer, child->issuer_len, issuer->subject, issuer->subject_len)) {
        return false;
    }
    s->name_matched = true;
    if (child->sig_type == X509_SIG_UNSUPPORTED) {
        s->unsupported_sig = true;
        return false;
    }
    if (!x509_verify_signature(issuer, child->sig_type, child->sig_hash, child->pss_salt_len, child->tbs,
                               child->tbs_len, child->sig, child->sig_len)) {
        s->signature_failed = true;
        return false;
    }
    return true;
}

// Depth-first: path[0..depth] is fixed, find an issuer for path[depth].
static bool extend(search* s, int depth) {
    const x509_cert* cur = &s->path[depth];
    for (uint32_t i = 0; i < s->roots->count; i++) {
        x509_cert root;
        if (!x509_parse(s->roots->entry[i].der, s->roots->entry[i].len, &root) || !issued_by(s, cur, &root)) {
            continue;
        }
        s->path[depth + 1] = root;
        cert_error e = check_path(s->path, depth + 2, s->host, s->now);
        if (e == CERT_OK) {
            return true;
        }
        if (s->path_error == CERT_OK) {
            s->path_error = e;
        }
    }
    if (depth == MAX_DEPTH) {
        return false;
    }
    for (int i = 0; i < s->inter_count; i++) {
        if (s->used[i] || !issued_by(s, cur, &s->inter[i])) {
            continue;
        }
        s->used[i] = true;
        s->path[depth + 1] = s->inter[i];
        if (extend(s, depth + 1)) {
            return true;
        }
        s->used[i] = false;
    }
    return false;
}

cert_error cert_verify(const cert_roots* roots, const uint8_t* const* chain, const size_t* chain_len, int count,
                       const char* host, int64_t now, x509_cert* leaf_out) {
    search s;  // ~4KB: fine on a ring3 stack
    if (count < 1) {
        return CERT_ERR_PARSE;
    }
    s.roots = roots;
    s.host = host;
    s.now = now;
    s.name_matched = false;
    s.signature_failed = false;
    s.unsupported_sig = false;
    s.path_error = CERT_OK;
    if (!x509_parse(chain[0], chain_len[0], &s.path[0])) {
        return CERT_ERR_PARSE;
    }
    if (leaf_out) {
        *leaf_out = s.path[0];
    }
    s.inter_count = 0;
    for (int i = 1; i < count && s.inter_count < MAX_CHAIN; i++) {
        // An extra certificate that doesn't parse can't be on any path we
        // could accept; skip it rather than fail the connection.
        if (x509_parse(chain[i], chain_len[i], &s.inter[s.inter_count])) {
            s.used[s.inter_count] = false;
            s.inter_count++;
        }
    }
    if (extend(&s, 0)) {
        return CERT_OK;
    }
    if (s.path_error != CERT_OK) {
        return s.path_error;
    }
    const x509_cert* leaf = &s.path[0];
    if (x509_name_equal(leaf->issuer, leaf->issuer_len, leaf->subject, leaf->subject_len) &&
        x509_verify_signature(leaf, leaf->sig_type, leaf->sig_hash, leaf->pss_salt_len, leaf->tbs, leaf->tbs_len,
                              leaf->sig, leaf->sig_len)) {
        return CERT_ERR_SELF_SIGNED;
    }
    if (s.signature_failed) {
        return CERT_ERR_BAD_SIGNATURE;
    }
    return s.unsupported_sig ? CERT_ERR_UNSUPPORTED_SIGNATURE : CERT_ERR_UNTRUSTED;
}

const char* cert_error_string(cert_error err) {
    switch (err) {
        case CERT_OK: return "ok";
        case CERT_ERR_PARSE: return "certificate malformed or unsupported";
        case CERT_ERR_UNTRUSTED: return "certificate not issued by a trusted root";
        case CERT_ERR_SELF_SIGNED: return "self-signed certificate";
        case CERT_ERR_BAD_SIGNATURE: return "certificate signature invalid";
        case CERT_ERR_EXPIRED: return "certificate expired";
        case CERT_ERR_NOT_YET_VALID: return "certificate not yet valid";
        case CERT_ERR_NOT_CA: return "issuer is not a CA";
        case CERT_ERR_PATH_LENGTH: return "certificate path too long";
        case CERT_ERR_KEY_USAGE: return "key usage does not allow this";
        case CERT_ERR_NOT_SERVER_AUTH: return "certificate not for TLS servers";
        case CERT_ERR_HOSTNAME: return "certificate is for a different host";
        case CERT_ERR_NAME_CONSTRAINTS: return "host outside the issuer's name constraints";
        case CERT_ERR_WEAK_KEY: return "RSA key shorter than 2048 bits";
        case CERT_ERR_UNSUPPORTED_SIGNATURE: return "certificate signed with an unsupported algorithm (SHA-1?)";
    }
    return "unknown certificate error";
}
