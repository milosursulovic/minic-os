// Host test for proc/lib/tls/cert_verify.c: every case in
// build/tls_test/cases.txt (tools/tls_test/mkcerts.sh) must come out with
// exactly the expected result. Exit status 1 on any mismatch.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "../../proc/lib/tls/cert_verify.h"

static const char* const NAMES[] = {
    "ok", "parse", "untrusted", "self_signed", "bad_signature", "expired", "not_yet_valid", "not_ca",
    "path_length", "key_usage", "not_server_auth", "hostname", "name_constraints", "weak_key", "unsupported_signature",
};

static uint8_t* read_file(const char* path, size_t* len) {
    FILE* f = fopen(path, "rb");
    if (!f) {
        perror(path);
        exit(2);
    }
    fseek(f, 0, SEEK_END);
    *len = (size_t) ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t* buf = malloc(*len + 1);
    if (fread(buf, 1, *len, f) != *len) {
        exit(2);
    }
    fclose(f);
    buf[*len] = 0;
    return buf;
}

static int b64(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

// PEM file -> up to `max` DER certificates.
static int pem_certs(const char* text, uint8_t** der, size_t* der_len, int max) {
    int count = 0;
    const char* p = text;
    while (count < max && (p = strstr(p, "-----BEGIN CERTIFICATE-----"))) {
        p = strchr(p, '\n') + 1;
        const char* end = strstr(p, "-----END CERTIFICATE-----");
        uint8_t* out = malloc((size_t) (end - p));
        size_t n = 0;
        uint32_t acc = 0;
        int bits = 0;
        for (; p < end; p++) {
            int v = b64(*p);
            if (v < 0) continue;
            acc = (acc << 6) | (uint32_t) v;
            bits += 6;
            if (bits >= 8) {
                bits -= 8;
                out[n++] = (uint8_t) (acc >> bits);
            }
        }
        der[count] = out;
        der_len[count] = n;
        count++;
    }
    return count;
}

int main(int argc, char** argv) {
    if (argc == 4) {
        // cert_test <roots.der> <chain.pem> <host>: one real chain.
        size_t roots_len, pem_len;
        uint8_t* roots_der = read_file(argv[1], &roots_len);
        static cert_roots roots;
        cert_roots_init(&roots);
        bool added = cert_roots_add(&roots, roots_der, roots_len);
        char* pem = (char*) read_file(argv[2], &pem_len);
        uint8_t* der[8];
        size_t der_len[8];
        int n = pem_certs(pem, der, der_len, 8);
        cert_error e = cert_verify(&roots, (const uint8_t* const*) der, der_len, n, argv[3], (int64_t) time(NULL), NULL);
        printf("%s: roots %u (skipped %u%s), chain %d certs: %s\n", argv[3], roots.count, roots.skipped,
               added ? "" : ", buffer rejected", n, cert_error_string(e));
        return e != CERT_OK;
    }
    const char* dir = argc > 1 ? argv[1] : "build/tls_test";
    char path[512];
    size_t roots_len, cases_len;
    snprintf(path, sizeof(path), "%s/roots.der", dir);
    uint8_t* roots_der = read_file(path, &roots_len);
    static cert_roots roots;
    cert_roots_init(&roots);
    if (!cert_roots_add(&roots, roots_der, roots_len)) {
        fprintf(stderr, "roots.der rejected\n");
        return 2;
    }
    snprintf(path, sizeof(path), "%s/cases.txt", dir);
    char* cases = (char*) read_file(path, &cases_len);

    int failed = 0, total = 0;
    for (char* line = strtok(cases, "\n"); line; line = strtok(NULL, "\n")) {
        char expected[64], host[256], file[256];
        if (sscanf(line, "%63s %255s %255s", expected, host, file) != 3) continue;
        snprintf(path, sizeof(path), "%s/%s", dir, file);
        size_t pem_len;
        char* pem = (char*) read_file(path, &pem_len);
        uint8_t* der[8];
        size_t der_len[8];
        int n = pem_certs(pem, der, der_len, 8);
        cert_error e = cert_verify(&roots, (const uint8_t* const*) der, der_len, n, host, (int64_t) time(NULL), NULL);
        const char* got = (unsigned) e < sizeof(NAMES) / sizeof(NAMES[0]) ? NAMES[e] : "?";
        bool ok = strcmp(got, expected) == 0;
        printf("%-4s %-16s %-18s %s (%s)\n", ok ? "ok" : "FAIL", file, host, got, cert_error_string(e));
        failed += !ok;
        total++;
        for (int i = 0; i < n; i++) free(der[i]);
        free(pem);
    }
    printf("cert cases: %d, failed %d (roots %u, skipped %u)\n", total, failed, roots.count, roots.skipped);
    return failed != 0;
}
