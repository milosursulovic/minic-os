#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

// Real Thread object (71-73).
bool syscall_thread(uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t* result);

#pragma GCC visibility pop
