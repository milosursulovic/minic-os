#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

// Channel send/receive/open (7/8/9) + structured-payload variants
// (85/86, Faza I point 8 item 4).
bool syscall_channel(uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t* result);

#pragma GCC visibility pop
