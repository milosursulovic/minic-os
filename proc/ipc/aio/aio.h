#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

// Async I/O with completion queues (Faza I point 7). A process creates a
// completion queue (OBJ_COMPLETION_QUEUE), submits async operations
// against handles it already holds (File read/write, Pipe read), each
// tagged with a caller-chosen uint64_t, and later reaps {tag, result} pairs
// from the queue - blocking (cq_wait) or not (cq_poll).
//
// One kernel task (aio_worker_entry) performs the operations. It sleeps
// until aio_kick() - called on every submit and every pipe write - so a
// pending pipe read costs nothing while the pipe stays empty, and
// completes as soon as data arrives.
//
// Data never crosses address spaces inside the worker: a read lands in
// the request's own kernel buffer, and is copied into the caller's buffer
// when the caller reaps the completion (in its own context); a write's
// data is copied in at submit time.

#define AIO_REQUEST_SLOTS 16
#define AIO_BUF_SIZE 512
#define CQ_SLOTS 8
#define CQ_DEPTH 8  // max requests in flight (submitted, not yet reaped) per queue

#define AIO_OP_FILE_READ 1
#define AIO_OP_FILE_WRITE 2
#define AIO_OP_PIPE_READ 3

typedef struct {
    bool used;
    bool complete;
    int op;              // AIO_OP_*
    int process_index;   // submitter
    int cq_index;
    int target;          // g_open_files[] slot or g_pipes[] index, per op
    uint64_t user_buf;        // where a read's data goes at reap time
    uint32_t len;
    uint64_t tag;
    int64_t result;          // bytes transferred, or -1
    uint8_t kbuf[AIO_BUF_SIZE];
} aio_request;

typedef struct {
    bool used;
    int owner_process;
    int ring[CQ_DEPTH];  // completed request indexes, FIFO
    uint32_t head;
    uint32_t count;
    uint32_t inflight;        // submitted and not yet reaped - bounds ring use
    bool nonempty;       // == (count > 0); cq_wait()'s waiting_on target
} completion_queue;

// What a reap hands back to the caller.
typedef struct {
    uint64_t tag;
    int64_t result;
} aio_completion;

int cq_create(int process_index);   // queue index, or -1
void cq_destroy(int cq_index);      // drops its pending requests too
// 0 on success; -1 for a full queue (CQ_DEPTH in flight), no free request
// slot, or len 0 / > AIO_BUF_SIZE. The caller has already checked the
// handles; target is the resolved file slot / pipe index.
int aio_submit(int process_index, int cq_index, int op, int target, uint64_t user_buf, uint32_t len, uint64_t tag);
// Pops one completion into *out (and the read data into the request's
// user buffer): 1 if one was ready, 0 if the queue was empty.
int cq_poll(int process_index, int cq_index, aio_completion* out);
// Blocks until a completion is ready, then behaves like cq_poll(): 1, or
// -1 if the queue has nothing in flight (waiting would never end).
int cq_wait(int process_index, int cq_index, aio_completion* out);
void aio_kick(void);
void aio_worker_entry(void);
// Process teardown: drops every queue and request the process owns.
void aio_process_exit(int process_index);

#pragma GCC visibility pop
