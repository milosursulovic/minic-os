#pragma once
#include "core.h"

// Cryptographically secure random bytes from the kernel CSPRNG (syscall
// 176, kernel/security/random/): keys, nonces, anything that must not be
// guessable. buf must be writable memory of this process; at most 64KB
// per call. False if the kernel refused the buffer.
static __attribute__((unused)) bool gt_random(void* buf, uint32_t len) {
    return gt_syscall(176, (uint64_t) buf, len, 0) == len;
}
