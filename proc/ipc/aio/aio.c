// Async I/O with completion queues (Faza I point 7) - see aio.h.

#include "aio.h"
#include "../file/file.h"
#include "../pipe/pipe.h"
#include "../../../kernel/sched/task.h"

static uint64_t disable_interrupts(void) {
    uint64_t saved_flags;
    __asm__ volatile("pushfq\n\tpop %0\n\tcli" : "=r"(saved_flags) : : "memory");
    return saved_flags;
}

static void restore_interrupts(uint64_t saved_flags) {
    __asm__ volatile("push %0\n\tpopfq" : : "r"(saved_flags) : "memory", "cc");
}

static aio_request g_aio_requests[AIO_REQUEST_SLOTS];
static completion_queue g_completion_queues[CQ_SLOTS];
static volatile bool g_aio_kick;

static bool owns_queue(int process_index, int cq_index) {
    return cq_index >= 0 && cq_index < CQ_SLOTS && g_completion_queues[cq_index].used
        && g_completion_queues[cq_index].owner_process == process_index;
}

void aio_kick(void) {
    g_aio_kick = true;
}

int cq_create(int process_index) {
    uint64_t saved_flags = disable_interrupts();
    int i = 0;
    while (i < CQ_SLOTS) {
        completion_queue* q = &g_completion_queues[i];
        if (!q->used) {
            q->used = true;
            q->owner_process = process_index;
            q->head = 0;
            q->count = 0;
            q->inflight = 0;
            q->nonempty = false;
            restore_interrupts(saved_flags);
            return i;
        }
        i = i + 1;
    }
    restore_interrupts(saved_flags);
    return -1;
}

void cq_destroy(int cq_index) {
    if (cq_index < 0 || cq_index >= CQ_SLOTS) {
        return;
    }
    uint64_t saved_flags = disable_interrupts();
    int i = 0;
    while (i < AIO_REQUEST_SLOTS) {
        if (g_aio_requests[i].used && g_aio_requests[i].cq_index == cq_index) {
            g_aio_requests[i].used = false;
        }
        i = i + 1;
    }
    g_completion_queues[cq_index].used = false;
    restore_interrupts(saved_flags);
}

int aio_submit(int process_index, int cq_index, int op, int target, uint64_t user_buf, uint32_t len, uint64_t tag) {
    if (len == 0 || len > AIO_BUF_SIZE) {
        return -1;
    }
    uint64_t saved_flags = disable_interrupts();
    if (!owns_queue(process_index, cq_index) || g_completion_queues[cq_index].inflight >= CQ_DEPTH) {
        restore_interrupts(saved_flags);
        return -1;
    }
    int slot = -1;
    int i = 0;
    while (i < AIO_REQUEST_SLOTS && slot < 0) {
        if (!g_aio_requests[i].used) {
            slot = i;
        }
        i = i + 1;
    }
    if (slot < 0) {
        restore_interrupts(saved_flags);
        return -1;
    }
    aio_request* r = &g_aio_requests[slot];
    r->op = op;
    r->process_index = process_index;
    r->cq_index = cq_index;
    r->target = target;
    r->user_buf = user_buf;
    r->len = len;
    r->tag = tag;
    r->result = -1;
    r->complete = false;
    if (op == AIO_OP_FILE_WRITE) {
        // Copied now, in the submitter's own address space - the caller
        // may reuse its buffer the moment submit returns.
        const uint8_t* src = (const uint8_t*) user_buf;
        uint32_t b = 0;
        while (b < len) {
            r->kbuf[b] = src[b];
            b = b + 1;
        }
    }
    g_completion_queues[cq_index].inflight = g_completion_queues[cq_index].inflight + 1;
    r->used = true;  // last: the worker only ever looks at used slots
    restore_interrupts(saved_flags);
    aio_kick();
    return 0;
}

int cq_poll(int process_index, int cq_index, aio_completion* out) {
    uint64_t saved_flags = disable_interrupts();
    if (!owns_queue(process_index, cq_index)) {
        restore_interrupts(saved_flags);
        return -1;
    }
    completion_queue* q = &g_completion_queues[cq_index];
    if (q->count == 0) {
        restore_interrupts(saved_flags);
        return 0;
    }
    int slot = q->ring[q->head];
    q->head = (q->head + 1) % CQ_DEPTH;
    q->count = q->count - 1;
    q->nonempty = q->count > 0;
    q->inflight = q->inflight - 1;
    restore_interrupts(saved_flags);

    // The request is off the ring and its slot still held, so nothing else
    // touches it: safe to copy with interrupts back on. We run in the
    // submitting process's own context (owns_queue above), so user_buf
    // resolves in the right address space.
    aio_request* r = &g_aio_requests[slot];
    if (r->op != AIO_OP_FILE_WRITE && r->result > 0) {
        uint8_t* dst = (uint8_t*) r->user_buf;
        int64_t b = 0;
        while (b < r->result) {
            dst[b] = r->kbuf[b];
            b = b + 1;
        }
    }
    out->tag = r->tag;
    out->result = r->result;
    r->used = false;
    return 1;
}

int cq_wait(int process_index, int cq_index, aio_completion* out) {
    if (!owns_queue(process_index, cq_index)) {
        return -1;
    }
    completion_queue* q = &g_completion_queues[cq_index];
    if (q->inflight == 0) {
        return -1;
    }
    wait_until_true(&q->nonempty);
    return cq_poll(process_index, cq_index, out);
}

// Runs the operation if it can complete now; false = still pending (a
// pipe read on an empty pipe).
static bool aio_perform(aio_request* r) {
    if (r->op == AIO_OP_FILE_READ) {
        r->result = g_open_files[r->target].used ? file_object_read(r->target, r->kbuf, r->len) : -1;
        return true;
    }
    if (r->op == AIO_OP_FILE_WRITE) {
        r->result = g_open_files[r->target].used ? file_object_write(r->target, r->kbuf, r->len) : -1;
        return true;
    }
    if (r->op == AIO_OP_PIPE_READ) {
        uint32_t n = pipe_read(r->target, r->kbuf, r->len);
        if (n == 0) {
            return false;
        }
        r->result = (int64_t) n;
        return true;
    }
    r->result = -1;
    return true;
}

void aio_worker_entry(void) {
    for (;;) {
        g_aio_kick = false;  // anything kicked after this line re-runs the scan
        int i = 0;
        while (i < AIO_REQUEST_SLOTS) {
            aio_request* r = &g_aio_requests[i];
            if (r->used && !r->complete && aio_perform(r)) {
                uint64_t saved_flags = disable_interrupts();
                // Re-check: the owner may have exited (or destroyed the
                // queue) while the operation ran.
                if (r->used && g_completion_queues[r->cq_index].used) {
                    completion_queue* q = &g_completion_queues[r->cq_index];
                    q->ring[(q->head + q->count) % CQ_DEPTH] = i;  // inflight <= CQ_DEPTH: never overflows
                    q->count = q->count + 1;
                    q->nonempty = true;
                    r->complete = true;
                }
                restore_interrupts(saved_flags);
            }
            i = i + 1;
        }
        wait_until_true(&g_aio_kick);
    }
}

void aio_process_exit(int process_index) {
    int i = 0;
    while (i < CQ_SLOTS) {
        if (g_completion_queues[i].used && g_completion_queues[i].owner_process == process_index) {
            cq_destroy(i);
        }
        i = i + 1;
    }
}
