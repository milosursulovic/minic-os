#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

// Device Manager registry - legacy raw device_list (64) plus the real
// handle+rights-gated Device object (90-92, Faza I point 2 item 5).
bool syscall_device(uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t* result);

#pragma GCC visibility pop
