#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

// 32 random bits from the kernel CSPRNG (kernel/security/random/) - used
// to be a boot-seeded xorshift32, predictable from the boot time alone.
// For byte buffers (keys, nonces) call random_bytes() directly.
uint32_t rand_next(void);

// base + a random page-aligned offset within ASLR_SLOTS pages - see
// kernel/services/service_manager.c/kernel/syscall/syscall.c/kmain.c for
// real call sites (every place THIS kernel decides where to load a
// process, as opposed to a ring3-controlled address like syscall 6).
#define ASLR_SLOTS 512  // 512 * 4096 = 2MB window
uint64_t randomize_load_vaddr(uint64_t base);

#pragma GCC visibility pop
