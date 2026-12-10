// The userland crypto library (proc/lib/crypto/) checked from ring3.
// Spawned by the shell's `cryptotest`. It runs the embedded test vectors
// (vectors.h - a sample of the set the host harness runs in full, same
// runner) through the -O2 ring3 build of the library, then does a key
// agreement with fresh CSPRNG keys on each curve: both sides must derive
// the same secret.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../../gui_toolkit.h"
#include "runner.h"
#include "vectors.h"
#include "../../lib/crypto/ec.h"
#include "../../lib/crypto/x25519.h"

static uint64_t first8(const uint8_t* p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) {
        v = (v << 8) | p[i];
    }
    return v;
}

static void report_failure(uint32_t line, const char* text, size_t len) {
    (void) text;
    (void) len;
    gt_debug_print("crypto: FAILED vector line=0x", line);
}

static bool same(const uint8_t* a, const uint8_t* b, size_t len) {
    for (size_t i = 0; i < len; i++) {
        if (a[i] != b[i]) {
            return false;
        }
    }
    return true;
}

static bool x25519_agreement(void) {
    uint8_t a[32], b[32], pa[32], pb[32], sa[32], sb[32];
    if (!gt_random(a, 32) || !gt_random(b, 32)) {
        return false;
    }
    x25519_base(pa, a);
    x25519_base(pb, b);
    bool ok = x25519(sa, a, pb) && x25519(sb, b, pa);
    gt_debug_print("crypto: x25519 shared[0..8]=0x", first8(sa));
    return ok && same(sa, sb, 32);
}

// Draws private keys until one lands in [1, n-1] (ec_public_key refuses
// the rest).
static bool ec_keypair(ec_curve curve, uint8_t* priv, uint8_t* pub) {
    for (int tries = 0; tries < 8; tries++) {
        if (gt_random(priv, ec_bytes(curve)) && ec_public_key(curve, priv, pub)) {
            return true;
        }
    }
    return false;
}

static bool ec_agreement(ec_curve curve) {
    size_t n = ec_bytes(curve);
    uint8_t a[EC_MAX_BYTES], b[EC_MAX_BYTES];
    uint8_t pa[1 + 2 * EC_MAX_BYTES], pb[1 + 2 * EC_MAX_BYTES];
    uint8_t sa[EC_MAX_BYTES], sb[EC_MAX_BYTES];
    if (!ec_keypair(curve, a, pa) || !ec_keypair(curve, b, pb)) {
        return false;
    }
    bool ok = ec_ecdh(curve, a, pb, 1 + 2 * n, sa) && ec_ecdh(curve, b, pa, 1 + 2 * n, sb);
    gt_debug_print("crypto: ecdh shared[0..8]=0x", first8(sa));
    return ok && same(sa, sb, n);
}

__attribute__((section(".text.start")))
void _start(void) {
    uint64_t start = gt_get_ticks();
    runner_result r;
    run_vectors(g_vectors, sizeof(g_vectors) - 1, &r, report_failure);
    gt_debug_print("crypto: vectors passed=0x", r.passed);
    gt_debug_print("crypto: vectors failed=0x", r.failed);
    gt_debug_print("crypto: vectors acceptable=0x", r.acceptable);
    gt_debug_print("crypto: vectors malformed=0x", r.malformed);
    gt_debug_print("crypto: vector ticks=0x", gt_get_ticks() - start);

    gt_debug_print("crypto: x25519 agreement ok=0x", x25519_agreement());
    gt_debug_print("crypto: p256 agreement ok=0x", ec_agreement(EC_P256));
    gt_debug_print("crypto: p384 agreement ok=0x", ec_agreement(EC_P384));
    gt_debug_print("crypto: done", 0);
    gt_syscall(12, 0, 0, 0);
}
