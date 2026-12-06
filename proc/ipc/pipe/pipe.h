#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

// A real byte-stream FIFO, unlike proc/ipc/channel/channel.h's single-
// slot uint64_t mailbox - matches roadmap point 8's own "Process A --stream-->
// Process B" diagram. Non-blocking (real partial-read/partial-write, 0
// on an empty read - same cooperative-polling style as io_request.h),
// backs syscalls 52-54.
#define PIPE_SLOTS 4
#define PIPE_BUF_SIZE 256

typedef struct {
    bool used;
    uint8_t buffer[PIPE_BUF_SIZE];
    uint32_t read_pos;
    uint32_t write_pos;
    uint32_t count;  // bytes currently buffered
    bool nonempty;  // == (count > 0); a blocking reader's waiting_on target
} pipe_buffer;

extern pipe_buffer g_pipes[PIPE_SLOTS];

int alloc_pipe(void);
// Writes up to (PIPE_BUF_SIZE - count) bytes - real partial-write
// semantics if the pipe is nearly full, not silently dropping the rest.
// Returns the real byte count written.
uint32_t pipe_write(int index, const uint8_t* data, uint32_t len);
// Reads up to min(max_len, count) bytes. Returns the real byte count
// read - 0 if empty, never blocks.
uint32_t pipe_read(int index, uint8_t* out, uint32_t max_len);

#pragma GCC visibility pop
