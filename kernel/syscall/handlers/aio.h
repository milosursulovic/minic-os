#pragma once
#include "../../../types.h"

#pragma GCC visibility push(hidden)

// Async I/O + completion queues (Faza I point 7) - 114 cq_create,
// 115 aio_submit, 116 cq_poll, 117 cq_wait, 118 pipe_read_wait.
bool syscall_aio(u64 num, u64 a1, u64 a2, u64 a3, u64* result);

#pragma GCC visibility pop
