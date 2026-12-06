#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

// Process lifecycle - 3 (query handle), 6 (spawn from VFS path), 10
// (open_process), 11 (spawn_builtin), 12 (process_exit), 49
// (sys_setuid), plus the builtin-service registry (14/15
// register/unregister_service) - kept together since 11's own
// builtin_program_bounds() directly reads the exact state 14/15 write.
bool syscall_process(uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t* result);

#pragma GCC visibility pop
