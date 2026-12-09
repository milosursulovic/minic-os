#include "random.h"
#include "../chacha20/chacha20.h"
#include "../hash/sha256.h"
#include "../../drivers/rtc/rtc.h"
#include "../../isr/isr.h"

#define EVENT_SLOTS 32               // interrupt timings collected between reseeds
#define RANDOM_RESEED_EVENTS 256     // new events before the pool is folded in again
#define JITTER_SAMPLES 512

static uint32_t g_key[8];
static uint32_t g_counter;
static uint32_t g_nonce[3];  // advances whenever the counter wraps
static bool g_seeded;

// Written from interrupt context on any CPU without a lock: a lost or torn
// update only loses a little entropy, never correctness.
static volatile uint64_t g_events[EVENT_SLOTS];
static volatile uint64_t g_event_count;
static uint64_t g_events_at_reseed;

// Local critical section (this file's own, like rtc.c's): the DRBG state
// is shared by every caller.
static uint64_t disable_interrupts(void) {
    uint64_t saved_flags;
    __asm__ volatile("pushfq\n\tpop %0\n\tcli" : "=r"(saved_flags) : : "memory");
    return saved_flags;
}

static void restore_interrupts(uint64_t saved_flags) {
    __asm__ volatile("push %0\n\tpopfq" : : "r"(saved_flags) : "memory", "cc");
}

static uint64_t rdtsc(void) {
    uint32_t lo;
    uint32_t hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t) hi << 32) | lo;
}

static void cpuid(uint32_t leaf, uint32_t sub, uint32_t* a, uint32_t* b, uint32_t* c, uint32_t* d) {
    __asm__ volatile("cpuid" : "=a"(*a), "=b"(*b), "=c"(*c), "=d"(*d) : "a"(leaf), "c"(sub));
}

bool random_has_rdrand(void) {
    uint32_t a, b, c, d;
    cpuid(1, 0, &a, &b, &c, &d);
    return (c & (1u << 30)) != 0;
}

bool random_has_rdseed(void) {
    uint32_t a, b, c, d;
    cpuid(0, 0, &a, &b, &c, &d);
    if (a < 7) {
        return false;
    }
    cpuid(7, 0, &a, &b, &c, &d);
    return (b & (1u << 18)) != 0;
}

// Both may transiently fail (CF=0) - retried a few times, then given up
// on for this call: they are one source among several, never the only one.
static bool hw_random(bool seed, uint64_t* out) {
    for (int tries = 0; tries < 10; tries++) {
        uint8_t ok;
        uint64_t v;
        if (seed) {
            __asm__ volatile("rdseed %0; setc %1" : "=r"(v), "=qm"(ok) : : "cc");
        } else {
            __asm__ volatile("rdrand %0; setc %1" : "=r"(v), "=qm"(ok) : : "cc");
        }
        if (ok) {
            *out = v;
            return true;
        }
    }
    return false;
}

void random_add_event(uint64_t value) {
    uint64_t n = g_event_count;
    uint64_t slot = n % EVENT_SLOTS;
    g_events[slot] = (g_events[slot] << 7 | g_events[slot] >> 57) ^ rdtsc() ^ value;
    g_event_count = n + 1;
}

static void pool_add(sha256_ctx* pool, uint64_t v) {
    sha256_update(pool, (const uint8_t*) &v, sizeof(v));
}

// TSC deltas across a loop whose duration depends on cache/memory and
// interrupt timing: the low bits vary from run to run even on one CPU.
static void add_jitter(sha256_ctx* pool) {
    static volatile uint8_t scratch[4096];
    uint64_t prev = rdtsc();
    for (int i = 0; i < JITTER_SAMPLES; i++) {
        uint32_t steps = (uint32_t) (prev & 0x3F) + 16;
        for (uint32_t k = 0; k < steps; k++) {
            scratch[(prev * 131 + k * 67) & 4095] += (uint8_t) k;
        }
        uint64_t now = rdtsc();
        pool_add(pool, now - prev);
        prev = now;
    }
}

// key = SHA-256(old key || everything gathered since the last reseed).
static void reseed(void) {
    sha256_ctx pool;
    sha256_init(&pool);
    sha256_update(&pool, (const uint8_t*) g_key, sizeof(g_key));
    bool hw = false;
    if (random_has_rdseed()) {
        for (int i = 0; i < 4; i++) {
            uint64_t v;
            if (hw_random(true, &v)) {
                pool_add(&pool, v);
                hw = true;
            }
        }
    }
    if (random_has_rdrand()) {
        for (int i = 0; i < 8; i++) {
            uint64_t v;
            if (hw_random(false, &v)) {
                pool_add(&pool, v);
                hw = true;
            }
        }
    }
    for (int i = 0; i < EVENT_SLOTS; i++) {
        pool_add(&pool, g_events[i]);
    }
    pool_add(&pool, g_event_count);
    pool_add(&pool, g_tick_count);
    pool_add(&pool, rdtsc());
    if (!g_seeded || !hw) {
        uint8_t hour, minute, second, day, month;
        uint16_t year;
        rtc_read_time(&hour, &minute, &second);
        rtc_read_date(&day, &month, &year);
        pool_add(&pool, ((uint64_t) year << 40) | ((uint64_t) month << 32) | ((uint64_t) day << 24)
                            | ((uint64_t) hour << 16) | ((uint64_t) minute << 8) | second);
        add_jitter(&pool);
    }
    uint8_t digest[32];
    sha256_final(&pool, digest);
    for (int i = 0; i < 8; i++) {
        g_key[i] = (uint32_t) digest[4 * i] | ((uint32_t) digest[4 * i + 1] << 8) | ((uint32_t) digest[4 * i + 2] << 16)
                   | ((uint32_t) digest[4 * i + 3] << 24);
        digest[4 * i] = 0;
        digest[4 * i + 1] = 0;
        digest[4 * i + 2] = 0;
        digest[4 * i + 3] = 0;
    }
    g_events_at_reseed = g_event_count;
    g_seeded = true;
}

static void next_block(uint8_t out[64]) {
    chacha20_block(g_key, g_counter, g_nonce, out);
    g_counter++;
    if (g_counter == 0) {
        g_nonce[0]++;
    }
}

void random_bytes(void* out, uint64_t len) {
    uint64_t saved_flags = disable_interrupts();
    if (!g_seeded || g_event_count - g_events_at_reseed >= RANDOM_RESEED_EVENTS) {
        reseed();
    }
    uint8_t* dst = (uint8_t*) out;
    uint8_t block[64];
    while (len > 0) {
        next_block(block);
        uint64_t n = len < 64 ? len : 64;
        for (uint64_t i = 0; i < n; i++) {
            dst[i] = block[i];
        }
        dst += n;
        len -= n;
    }
    // Fast key erasure: the key that produced this output is gone.
    next_block(block);
    for (int i = 0; i < 8; i++) {
        g_key[i] = (uint32_t) block[4 * i] | ((uint32_t) block[4 * i + 1] << 8) | ((uint32_t) block[4 * i + 2] << 16)
                   | ((uint32_t) block[4 * i + 3] << 24);
    }
    for (int i = 0; i < 64; i++) {
        block[i] = 0;
    }
    restore_interrupts(saved_flags);
}
