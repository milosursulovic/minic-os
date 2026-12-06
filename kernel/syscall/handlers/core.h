#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

// Generic, object-system-wide syscalls, not tied to one resource type:
// 1 (debug print), 13 (handle_close), 83/84 (handle_grant/grant3).
bool syscall_core(uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t* result);

#pragma GCC visibility pop
