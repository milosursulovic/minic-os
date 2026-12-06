#pragma once
#include "core.h"

// Async I/O + completion queues (Faza I point 7) - wraps syscalls 114-118.
//
//   int cq = gt_cq_create();
//   gt_file_read_async(file, buf, 64, cq, /*tag=*/1);   // returns at once
//   ... do other work ...
//   gt_aio_completion c;
//   gt_cq_wait(cq, &c);   // c.tag == 1, c.result = bytes read, buf filled
//
// Every operation is tagged with a caller-chosen uint64_t so several can be in
// flight on one queue (up to 8); completions come back in the order they
// finish. A read's data lands in its buffer when its completion is
// reaped. len: 1-512 bytes per operation. Close the queue with
// gt_handle_close() (syscall 13).

#define GT_AIO_FILE_READ 1
#define GT_AIO_FILE_WRITE 2
#define GT_AIO_PIPE_READ 3

typedef struct __attribute__((packed)) {
    uint32_t op;
    int32_t target_handle;
    uint64_t buf;
    uint32_t len;
    uint64_t tag;
} gt_aio_submit_args;

typedef struct {
    uint64_t tag;
    int64_t result;  // bytes transferred, or -1
} gt_aio_completion;

static __attribute__((unused)) int gt_cq_create(void) {
    return (int) gt_syscall(114, 0, 0, 0);
}

static __attribute__((unused)) bool gt_aio_submit(int cq, uint32_t op, int target_handle, void* buf, uint32_t len, uint64_t tag) {
    gt_aio_submit_args args;
    args.op = op;
    args.target_handle = target_handle;
    args.buf = (uint64_t) buf;
    args.len = len;
    args.tag = tag;
    return gt_syscall(115, (uint64_t) cq, (uint64_t) &args, 0) == 0;
}

static __attribute__((unused)) bool gt_file_read_async(int file, void* buf, uint32_t len, int cq, uint64_t tag) {
    return gt_aio_submit(cq, GT_AIO_FILE_READ, file, buf, len, tag);
}

// The data is copied at submit time: buf may be reused immediately.
static __attribute__((unused)) bool gt_file_write_async(int file, const void* buf, uint32_t len, int cq, uint64_t tag) {
    return gt_aio_submit(cq, GT_AIO_FILE_WRITE, file, (void*) buf, len, tag);
}

// Completes as soon as the pipe holds data (with whatever is there, up to len).
static __attribute__((unused)) bool gt_pipe_read_async(int pipe, void* buf, uint32_t len, int cq, uint64_t tag) {
    return gt_aio_submit(cq, GT_AIO_PIPE_READ, pipe, buf, len, tag);
}

// Non-blocking: 1 = *out filled, 0 = nothing completed yet, -1 = bad handle.
static __attribute__((unused)) int gt_cq_poll(int cq, gt_aio_completion* out) {
    return (int) gt_syscall(116, (uint64_t) cq, (uint64_t) out, 0);
}

// Blocks until a completion is ready: 1, or -1 if nothing is in flight.
static __attribute__((unused)) int gt_cq_wait(int cq, gt_aio_completion* out) {
    return (int) gt_syscall(117, (uint64_t) cq, (uint64_t) out, 0);
}

// Synchronous pipe read: blocks until at least one byte is available.
// (gt_pipe_read() is the non-blocking form: returns 0 on an empty pipe.)
static __attribute__((unused)) int gt_pipe_read_wait(int pipe, uint8_t* buf, uint32_t len) {
    return (int) gt_syscall(118, (uint64_t) pipe, (uint64_t) buf, len);
}
