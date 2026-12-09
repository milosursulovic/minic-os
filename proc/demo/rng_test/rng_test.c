// The kernel CSPRNG's syscall (176, gt_random), checked from ring3.
// Spawned by the shell's `rngtest`. Each line it prints is a value the
// shell-side test checks: two requests differ, bad buffers are refused,
// a buffer on a not-yet-mapped page of the growable stack works, and a
// 64KB request's bits are balanced.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../../gui_toolkit.h"

#define BIG 65536

static uint8_t g_big[BIG + 1];

static uint64_t first8(const uint8_t* p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) {
        v = (v << 8) | p[i];
    }
    return v;
}

static __attribute__((noinline)) bool deep_request(uint8_t* out8) {
    // ~300KB below the current stack pointer: a page the kernel has to
    // map (growable stack) before it can write the bytes.
    volatile uint8_t here = 0;
    uint8_t* far = (uint8_t*) (((uint64_t) &here - 300 * 1024) & ~(uint64_t) 15);
    bool ok = gt_random(far, 32);
    for (int i = 0; i < 8; i++) {
        out8[i] = far[i];
    }
    return ok;
}

__attribute__((section(".text.start")))
void _start(void) {
    uint8_t a[32];
    uint8_t b[32];
    bool ok_a = gt_random(a, sizeof(a));
    bool ok_b = gt_random(b, sizeof(b));
    bool same = true;
    for (int i = 0; i < 32; i++) {
        same = same && a[i] == b[i];
    }
    gt_debug_print("rng: two 32-byte requests ok=0x", ok_a && ok_b);
    gt_debug_print("rng: a[0..8]=0x", first8(a));
    gt_debug_print("rng: b[0..8]=0x", first8(b));
    gt_debug_print("rng: a == b=0x", same);

    // Refused: the kernel's identity-mapped low memory, an unmapped
    // address, too long a request, and a length running off the end.
    gt_debug_print("rng: low kernel address refused=0x", !gt_random((void*) 0x100000, 16));
    gt_debug_print("rng: unmapped address refused=0x", !gt_random((void*) 0x700000000000ull, 16));
    gt_debug_print("rng: 64KB + 1 refused=0x", !gt_random(g_big, BIG + 1));
    gt_debug_print("rng: zero-length ok=0x", gt_random(g_big, 0));

    uint8_t deep[8];
    gt_debug_print("rng: fresh stack page ok=0x", deep_request(deep));
    gt_debug_print("rng: fresh stack page bytes=0x", first8(deep));

    gt_debug_print("rng: 64KB request ok=0x", gt_random(g_big, BIG));
    uint64_t ones = 0;
    for (int i = 0; i < BIG; i++) {
        for (uint8_t v = g_big[i]; v != 0; v &= (uint8_t) (v - 1)) {
            ones++;
        }
    }
    // 524288 bits: expect 262144, standard deviation 362.
    gt_debug_print("rng: ones in 524288 bits=0x", ones);
    gt_debug_print("rng: done", 0);
    gt_syscall(12, 0, 0, 0);
}
