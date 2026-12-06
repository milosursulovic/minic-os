#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

// Serviced by one worker task - "async" via cooperative multitasking, not DMA.
#define IO_REQUEST_SLOTS 4
#define IO_REQUEST_BUF_SIZE 512

typedef struct {
    bool used;
    bool done;
    bool is_write;
    char path[64];
    uint8_t buffer[IO_REQUEST_BUF_SIZE];
    uint32_t payload_len;  // for a write request: how many bytes of buffer to write
    int result;  // byte count, or -1 on failure - only meaningful once done
} io_request;

extern io_request g_io_requests[IO_REQUEST_SLOTS];

int alloc_io_request(const char* path);
int alloc_io_write_request(const char* path, uint8_t* payload, uint32_t payload_len);
void free_io_request(int slot_index);
void io_worker_entry(void);

#pragma GCC visibility pop
