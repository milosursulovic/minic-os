#pragma once
#include "../../../types.h"

#pragma GCC visibility push(hidden)

// Memory.map (Faza I point 4) - 111 mem_map, 112 mem_unmap, 113 mem_protect.
bool syscall_memory(u64 num, u64 a1, u64 a2, u64 a3, u64* result);

#pragma GCC visibility pop
