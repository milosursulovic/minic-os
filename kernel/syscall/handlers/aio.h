#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

// Async I/O + completion queues (Faza I point 7) - 114 cq_create,
// 115 aio_submit, 116 cq_poll, 117 cq_wait, 118 pipe_read_wait.
bool syscall_aio(uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t* result);

#pragma GCC visibility pop
