#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

// 99 (port_io_request) - Faza I point 14, item 14: the real capability-
// gated port I/O a ring3 driver process uses in place of direct in/out
// (which CPL3 code can't execute without a per-process IOPL/TSS I/O
// bitmap this kernel doesn't set up).
bool syscall_port_io(uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t* result);

#pragma GCC visibility pop
