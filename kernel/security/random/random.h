#pragma once

#include <stdbool.h>
#include <stdint.h>

// The kernel's cryptographically secure RNG (browser prerequisite P4):
// a ChaCha20 DRBG (kernel/security/chacha20/) keyed from a SHA-256
// entropy pool. Sources: RDSEED/RDRAND when the CPU has them, TSC timing
// jitter, the RTC, and the timing of every hardware interrupt. Without
// RDRAND (e.g. QEMU's default CPU) it still seeds - from jitter and
// interrupt timing alone.
//
// Output: each request is keystream from (key, counter); afterwards the
// key is replaced by fresh keystream ("fast key erasure"), so a later
// compromise of the state can't reproduce anything already handed out.
// The pool is folded into the key again every RANDOM_RESEED_EVENTS
// interrupts' worth of new events.

#pragma GCC visibility push(hidden)

// Fills out with len random bytes. Seeds itself on first use.
void random_bytes(void* out, uint64_t len);

// Mixes one event's timing into the pool: the TSC at the call plus
// value. Lock-free and cheap enough for every interrupt.
void random_add_event(uint64_t value);

// For tests/diagnostics: true if the CPU offers RDRAND / RDSEED.
bool random_has_rdrand(void);
bool random_has_rdseed(void);

#pragma GCC visibility pop
