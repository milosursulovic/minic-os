#pragma once
#include "core.h"

// Real byte-stream Pipe (proc/ipc/pipe/pipe.h) - unlike a Channel's
// single-value mailbox, a real FIFO with partial-read/partial-write
// semantics. mode 0=receive/1=send, same shape as gt_file_open's mode
// (proc/gui_toolkit/file.h). Syscalls 52-54. Split out of the former
// single gui_toolkit.h.

static __attribute__((unused)) int gt_pipe_open(int raw_index, int mode) {
    uint64_t result = gt_syscall(52, (uint64_t) raw_index, (uint64_t) mode, 0);
    if (result == (uint64_t) -1) {
        return -1;
    }
    return (int) result;
}

static __attribute__((unused)) int gt_pipe_write(int handle, const uint8_t* data, uint32_t len) {
    return (int) gt_syscall(53, (uint64_t) handle, (uint64_t) data, (uint64_t) len);
}

static __attribute__((unused)) int gt_pipe_read(int handle, uint8_t* buf, uint32_t max_len) {
    return (int) gt_syscall(54, (uint64_t) handle, (uint64_t) buf, (uint64_t) max_len);
}
