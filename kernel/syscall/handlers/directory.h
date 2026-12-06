#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

// Real Directory object type (87-89, Faza I point 2 item 5).
bool syscall_directory(uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t* result);

#pragma GCC visibility pop
