#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

// Memory.map (Faza I point 4) - 111 mem_map, 112 mem_unmap, 113 mem_protect.
bool syscall_memory(uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t* result);

#pragma GCC visibility pop
