#pragma once
#include "core.h"

// Real Thread object (Faza I point 3) - a second concurrent execution
// context sharing THIS process's own address space, wraps syscalls
// 71-73. Split out of the former single gui_toolkit.h.

// entry_vaddr is a real address within this same already-loaded image
// (e.g. the address of a function this program defines). Returns a real
// handle (>= 0) on success, -1 on failure - the same "small int or -1"
// shape every other gt_* wrapper returning a handle/id uses.
static __attribute__((unused)) int gt_thread_create(uint64_t entry_vaddr) {
    return (int) gt_syscall(71, entry_vaddr, 0, 0);
}

// Blocks until the target thread has exited. Not the same as any
// widget's *_poll() - a real, one-shot blocking wait, matching the
// kernel-side implementation (kernel/sched/task.c's own thread_join()).
static __attribute__((unused)) void gt_thread_join(int handle) {
    gt_syscall(72, (uint64_t) handle, 0, 0);
}

// Never returns.
static __attribute__((unused)) void gt_thread_exit(void) {
    gt_syscall(73, 0, 0, 0);
}

// Weighted round-robin priority (Faza I point 3): a thread with priority
// N gets N consecutive timer quanta before being preempted. Range 1-8,
// default 1. Pass GT_THREAD_SELF instead of a handle for the calling
// thread. Needs RIGHT_WRITE on the handle; true on success.
#define GT_THREAD_SELF (-1)
#define GT_THREAD_PRIORITY 0
#define GT_THREAD_TICKS_RUN 1  // CPU time, in timer ticks
#define GT_THREAD_STATE 2      // 0 runnable, 1 blocked, 2 exited

static __attribute__((unused)) bool gt_thread_set_priority(int handle, uint64_t priority) {
    return gt_syscall(106, (uint64_t) (int64_t) handle, priority, 0) == 0;
}

// field = one of GT_THREAD_PRIORITY/TICKS_RUN/STATE; (uint64_t) -1 on failure.
static __attribute__((unused)) uint64_t gt_thread_query(int handle, uint64_t field) {
    return gt_syscall(107, (uint64_t) (int64_t) handle, field, 0);
}
