#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

// Real Service Manager (crash-restart supervision) - 65-68. Distinct
// from handlers/process.c's 14/15 registry.
bool syscall_service_manager(uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t* result);

#pragma GCC visibility pop
