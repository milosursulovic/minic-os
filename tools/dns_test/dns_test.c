// Host test for proc/lib/dns/: crafted server replies through a fake
// transport - right answers, every way a reply can be not ours (wrong ID,
// another question, not a response), server errors, broken records - and
// a mutation fuzz of valid replies under ASan/UBSan. Exit status 1 on any
// mismatch.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../proc/lib/dns/dns.h"

// ---- reply builder ----

typedef struct {
    uint8_t p[DNS_MAX_PACKET];
    size_t len;
} packet;

static void put16(packet* r, uint16_t v) {
    r->p[r->len++] = (uint8_t) (v >> 8);
    r->p[r->len++] = (uint8_t) v;
}

static void put32(packet* r, uint32_t v) {
    put16(r, (uint16_t) (v >> 16));
    put16(r, (uint16_t) v);
}

// Header + the echoed question (copied from the query), no answers yet.
static void reply_start(packet* r, const uint8_t* query, size_t query_len, uint16_t id_xor, uint8_t flags2,
                        uint8_t flags3, uint16_t answers) {
    memcpy(r->p, query, query_len);
    r->len = query_len;
    r->p[0] ^= (uint8_t) (id_xor >> 8);
    r->p[1] ^= (uint8_t) id_xor;
    r->p[2] = flags2;
    r->p[3] = flags3;
    r->p[6] = (uint8_t) (answers >> 8);
    r->p[7] = (uint8_t) answers;
}

// A record whose owner is a pointer to the question name (offset 12).
static void add_record(packet* r, uint16_t type, uint32_t ttl, const uint8_t* data, uint16_t len) {
    put16(r, 0xC00C);
    put16(r, type);
    put16(r, 1);
    put32(r, ttl);
    put16(r, len);
    memcpy(r->p + r->len, data, len);
    r->len += len;
}

// ---- fake transport: replies produced from the query just sent ----

typedef void (*reply_fn)(const uint8_t* q, size_t qlen, int index, packet* out);

typedef struct {
    reply_fn make;
    int count;      // replies available per query
    int next;
    uint8_t query[DNS_MAX_PACKET];
    size_t query_len;
    int sends;
} fake;

static int fake_send(void* ctx, const uint8_t* data, size_t len) {
    fake* f = ctx;
    memcpy(f->query, data, len);
    f->query_len = len;
    f->next = 0;
    f->sends++;
    return (int) len;
}

static int fake_recv(void* ctx, uint8_t* buf, size_t len) {
    fake* f = ctx;
    if (f->next >= f->count) {
        return 0;  // timeout
    }
    packet r;
    f->make(f->query, f->query_len, f->next++, &r);
    size_t n = r.len < len ? r.len : len;
    memcpy(buf, r.p, n);
    return (int) n;
}

static uint32_t g_rng = 12345;
static uint32_t rnd(void) {
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 17;
    g_rng ^= g_rng << 5;
    return g_rng;
}

static bool fake_random(uint8_t* buf, size_t len) {
    for (size_t i = 0; i < len; i++) {
        buf[i] = (uint8_t) rnd();
    }
    return true;
}

static const uint8_t IP4[4] = {93, 184, 215, 14};
static const uint8_t IP6[16] = {0x26, 0x06, 0x28, 0x00, 0x02, 0x1f, 0xcb, 0x07, 0x68, 0x20, 0x80, 0xda, 0xaf, 0x6b, 0x8b, 0x2c};

// ---- scripted servers ----

static void good_a(const uint8_t* q, size_t ql, int i, packet* r) {
    (void) i;
    reply_start(r, q, ql, 0, 0x81, 0x80, 1);
    add_record(r, DNS_TYPE_A, 300, IP4, 4);
}

static void good_aaaa(const uint8_t* q, size_t ql, int i, packet* r) {
    (void) i;
    reply_start(r, q, ql, 0, 0x81, 0x80, 1);
    add_record(r, DNS_TYPE_AAAA, 60, IP6, 16);
}

static void cname_then_a(const uint8_t* q, size_t ql, int i, packet* r) {
    (void) i;
    reply_start(r, q, ql, 0, 0x81, 0x80, 2);
    const uint8_t target[] = {3, 'w', 'w', 'w', 0xC0, 0x0C};
    add_record(r, 5, 300, target, sizeof(target));
    add_record(r, DNS_TYPE_A, 300, IP4, 4);
}

// Index 0: forged (wrong ID), index 1: the real answer.
static void wrong_id_then_good(const uint8_t* q, size_t ql, int i, packet* r) {
    if (i == 0) {
        reply_start(r, q, ql, 0x1111, 0x81, 0x80, 1);
        const uint8_t evil[4] = {6, 6, 6, 6};
        add_record(r, DNS_TYPE_A, 300, evil, 4);
    } else {
        good_a(q, ql, i, r);
    }
}

static void only_wrong_id(const uint8_t* q, size_t ql, int i, packet* r) {
    reply_start(r, q, ql, (uint16_t) (1 + i), 0x81, 0x80, 1);
    const uint8_t evil[4] = {6, 6, 6, 6};
    add_record(r, DNS_TYPE_A, 300, evil, 4);
}

// Right ID, but an answer for another name: the last label byte changed.
static void other_question(const uint8_t* q, size_t ql, int i, packet* r) {
    (void) i;
    reply_start(r, q, ql, 0, 0x81, 0x80, 1);
    r->p[ql - 6] ^= 1;
    const uint8_t evil[4] = {6, 6, 6, 6};
    add_record(r, DNS_TYPE_A, 300, evil, 4);
}

static void not_response(const uint8_t* q, size_t ql, int i, packet* r) {
    (void) i;
    reply_start(r, q, ql, 0, 0x01, 0x00, 1);  // QR clear: our own query echoed back
    add_record(r, DNS_TYPE_A, 300, IP4, 4);
}

static void uppercase_echo(const uint8_t* q, size_t ql, int i, packet* r) {
    good_a(q, ql, i, r);
    for (size_t k = 12; k < ql - 4; k++) {
        if (r->p[k] >= 'a' && r->p[k] <= 'z') {
            r->p[k] -= 32;  // 0x20 bit randomization by a resolver
        }
    }
}

static void nxdomain(const uint8_t* q, size_t ql, int i, packet* r) {
    (void) i;
    reply_start(r, q, ql, 0, 0x81, 0x83, 0);
}

static void servfail(const uint8_t* q, size_t ql, int i, packet* r) {
    (void) i;
    reply_start(r, q, ql, 0, 0x81, 0x82, 0);
}

static void truncated(const uint8_t* q, size_t ql, int i, packet* r) {
    (void) i;
    reply_start(r, q, ql, 0, 0x83, 0x80, 0);
}

static void nodata(const uint8_t* q, size_t ql, int i, packet* r) {
    (void) i;
    reply_start(r, q, ql, 0, 0x81, 0x80, 0);
}

static void bad_rdlength(const uint8_t* q, size_t ql, int i, packet* r) {
    (void) i;
    reply_start(r, q, ql, 0, 0x81, 0x80, 1);
    const uint8_t five[5] = {1, 2, 3, 4, 5};
    add_record(r, DNS_TYPE_A, 300, five, 5);
}

static void rdlength_past_end(const uint8_t* q, size_t ql, int i, packet* r) {
    good_a(q, ql, i, r);
    r->p[r->len - 5] = 0x40;  // rdlength 64, with 4 bytes left
}

static void answer_count_lies(const uint8_t* q, size_t ql, int i, packet* r) {
    good_a(q, ql, i, r);
    r->p[7] = 0;
    r->p[6] = 9;  // 2304 answers, one present - but the first one is ours
}

static void name_runs_off(const uint8_t* q, size_t ql, int i, packet* r) {
    (void) i;
    reply_start(r, q, ql, 0, 0x81, 0x80, 1);
    r->p[r->len++] = 60;  // a 60-byte label in a packet that ends now
    r->p[r->len++] = 'x';
}

static void silent(const uint8_t* q, size_t ql, int i, packet* r) {
    (void) q;
    (void) ql;
    (void) i;
    (void) r;
}

static int g_failures;

static void check(const char* what, bool ok) {
    if (!ok) {
        printf("FAIL %s\n", what);
        g_failures++;
    }
}

static dns_result run(reply_fn make, int count, const char* name, uint16_t type, uint8_t* addr, uint32_t* ignored,
                      int* sends) {
    fake f = {make, count, 0, {0}, 0, 0};
    dns_transport t = {fake_send, fake_recv, &f, fake_random, 2};
    uint32_t ttl = 0;
    dns_result r = dns_resolve(&t, name, type, addr, &ttl, ignored);
    if (sends) {
        *sends = f.sends;
    }
    return r;
}

static void expect(const char* what, reply_fn make, int count, uint16_t type, dns_result want, const uint8_t* addr_want,
                   int ignored_want) {
    uint8_t addr[16] = {0};
    uint32_t ignored = 0;
    dns_result got = run(make, count, "example.com", type, addr, &ignored, NULL);
    char label[96];
    snprintf(label, sizeof(label), "%s: got %s", what, dns_result_string(got));
    check(label, got == want);
    if (addr_want) {
        snprintf(label, sizeof(label), "%s: address", what);
        check(label, memcmp(addr, addr_want, type == DNS_TYPE_AAAA ? 16 : 4) == 0);
    }
    if (ignored_want >= 0) {
        snprintf(label, sizeof(label), "%s: ignored %u", what, ignored);
        check(label, (int) ignored == ignored_want);
    }
    printf("%-34s %s (ignored %u)\n", what, dns_result_string(got), ignored);
}

static void fuzz(void) {
    // Valid replies with random byte flips and truncations: anything may
    // come back, but nothing may read or write out of bounds.
    uint8_t query[DNS_MAX_PACKET];
    size_t ql = dns_build_query("www.example.com", DNS_TYPE_A, 0x4242, query);
    reply_fn makers[] = {good_a, cname_then_a, good_aaaa};
    long answers = 0;
    for (int round = 0; round < 200000; round++) {
        packet r;
        makers[round % 3](query, ql, 0, &r);
        int flips = 1 + (int) (rnd() % 4);
        for (int k = 0; k < flips; k++) {
            r.p[rnd() % r.len] = (uint8_t) rnd();
        }
        size_t len = r.len - (rnd() % 4 == 0 ? rnd() % r.len : 0);
        uint8_t addr[16];
        uint32_t ttl;
        if (dns_parse_reply(query, ql, r.p, len, round % 3 == 2 ? DNS_TYPE_AAAA : DNS_TYPE_A, addr, &ttl) ==
            DNS_REPLY_ANSWER) {
            answers++;
        }
    }
    printf("fuzz: 200000 mutated replies parsed, %ld still answers\n", answers);
}

int main(void) {
    expect("A record", good_a, 1, DNS_TYPE_A, DNS_OK, IP4, 0);
    expect("AAAA record", good_aaaa, 1, DNS_TYPE_AAAA, DNS_OK, IP6, 0);
    expect("CNAME then A", cname_then_a, 1, DNS_TYPE_A, DNS_OK, IP4, 0);
    expect("forged wrong ID, then real", wrong_id_then_good, 2, DNS_TYPE_A, DNS_OK, IP4, 1);
    expect("only wrong IDs", only_wrong_id, 3, DNS_TYPE_A, DNS_TIMEOUT, NULL, 6);
    expect("answer to another question", other_question, 1, DNS_TYPE_A, DNS_TIMEOUT, NULL, 2);
    expect("not a response (QR=0)", not_response, 1, DNS_TYPE_A, DNS_TIMEOUT, NULL, 2);
    expect("0x20 case in the echo", uppercase_echo, 1, DNS_TYPE_A, DNS_OK, IP4, 0);
    expect("NXDOMAIN", nxdomain, 1, DNS_TYPE_A, DNS_NXDOMAIN, NULL, 0);
    expect("SERVFAIL", servfail, 1, DNS_TYPE_A, DNS_SERVER_ERROR, NULL, 0);
    expect("truncated", truncated, 1, DNS_TYPE_A, DNS_TRUNCATED, NULL, 0);
    expect("no record of that type", nodata, 1, DNS_TYPE_AAAA, DNS_NO_ADDRESS, NULL, 0);
    expect("A answer when AAAA asked", good_a, 1, DNS_TYPE_AAAA, DNS_NO_ADDRESS, NULL, 0);
    expect("A with 5-byte rdata", bad_rdlength, 1, DNS_TYPE_A, DNS_MALFORMED, NULL, 0);
    expect("rdlength past the end", rdlength_past_end, 1, DNS_TYPE_A, DNS_MALFORMED, NULL, 0);
    expect("answer count lies", answer_count_lies, 1, DNS_TYPE_A, DNS_OK, IP4, 0);
    expect("name runs off the packet", name_runs_off, 1, DNS_TYPE_A, DNS_MALFORMED, NULL, 0);

    int sends = 0;
    uint8_t addr[16];
    check("silent server: timeout", run(silent, 0, "example.com", DNS_TYPE_A, addr, NULL, &sends) == DNS_TIMEOUT);
    check("silent server: 2 attempts", sends == 2);
    printf("%-34s timeout after %d queries\n", "silent server", sends);

    // Names.
    char long_label[80];
    memset(long_label, 'a', 64);
    strcpy(long_label + 64, ".com");
    char long_name[300];
    for (int i = 0; i < 64; i++) {
        memcpy(long_name + i * 4, "abc.", 4);
    }
    strcpy(long_name + 256, "x");
    const char* bad[] = {"", ".", "a..b", ".a", "a b.com", "a/b", long_label, long_name};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        uint8_t q[DNS_MAX_PACKET];
        char label[64];
        snprintf(label, sizeof(label), "bad name #%zu refused", i);
        check(label, dns_build_query(bad[i], DNS_TYPE_A, 1, q) == 0);
    }
    uint8_t q1[DNS_MAX_PACKET], q2[DNS_MAX_PACKET];
    size_t l1 = dns_build_query("example.com.", DNS_TYPE_A, 7, q1);
    size_t l2 = dns_build_query("example.com", DNS_TYPE_A, 7, q2);
    check("trailing dot = same query", l1 == l2 && l1 == 29 && memcmp(q1, q2, l1) == 0);
    memset(long_label, 'a', 63);
    strcpy(long_label + 63, ".com");
    check("63-byte label accepted", dns_build_query(long_label, DNS_TYPE_A, 1, q1) != 0);
    printf("names: %zu invalid refused, trailing dot and 63-byte label accepted\n", sizeof(bad) / sizeof(bad[0]));

    fuzz();
    printf("failures: %d\n", g_failures);
    return g_failures != 0;
}
