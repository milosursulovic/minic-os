#include "pipe.h"
#include "../aio/aio.h"

// Same IF save/restore pattern as kernel/sched/task.c. A pipe's ring is
// read and written from different tasks (and, since Faza I point 7, from
// the aio worker too) - each pipe_read/pipe_write updates read_pos/
// write_pos/count together, so a preemption between those steps would
// lose an update to `count`.
static uint64_t disable_interrupts(void) {
    uint64_t saved_flags;
    __asm__ volatile("pushfq\n\tpop %0\n\tcli" : "=r"(saved_flags) : : "memory");
    return saved_flags;
}

static void restore_interrupts(uint64_t saved_flags) {
    __asm__ volatile("push %0\n\tpopfq" : : "r"(saved_flags) : "memory", "cc");
}

pipe_buffer g_pipes[PIPE_SLOTS];

int alloc_pipe(void) {
    int i = 0;
    while (i < PIPE_SLOTS) {
        if (!g_pipes[i].used) {
            g_pipes[i].used = true;
            g_pipes[i].read_pos = 0;
            g_pipes[i].write_pos = 0;
            g_pipes[i].count = 0;
            g_pipes[i].nonempty = false;
            return i;
        }
        i = i + 1;
    }
    return -1;
}

uint32_t pipe_write(int index, const uint8_t* data, uint32_t len) {
    pipe_buffer* p = &g_pipes[index];
    uint64_t saved_flags = disable_interrupts();
    uint32_t space = PIPE_BUF_SIZE - p->count;
    uint32_t n = len < space ? len : space;
    uint32_t i = 0;
    while (i < n) {
        p->buffer[p->write_pos] = data[i];
        p->write_pos = (p->write_pos + 1) % PIPE_BUF_SIZE;
        i = i + 1;
    }
    p->count = p->count + n;
    p->nonempty = p->count > 0;
    restore_interrupts(saved_flags);
    if (n > 0) {
        aio_kick();  // a pending async pipe read may now be completable
    }
    return n;
}

// Non-blocking: returns 0 at once when the pipe is empty.
uint32_t pipe_read(int index, uint8_t* out, uint32_t max_len) {
    pipe_buffer* p = &g_pipes[index];
    uint64_t saved_flags = disable_interrupts();
    uint32_t n = max_len < p->count ? max_len : p->count;
    uint32_t i = 0;
    while (i < n) {
        out[i] = p->buffer[p->read_pos];
        p->read_pos = (p->read_pos + 1) % PIPE_BUF_SIZE;
        i = i + 1;
    }
    p->count = p->count - n;
    p->nonempty = p->count > 0;
    restore_interrupts(saved_flags);
    return n;
}
