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

// SMP (Faza I point 1): which CPUs a thread may run on. Bit n = CPU n;
// bits beyond the CPUs online are ignored, an empty mask is refused.
// Restricting GT_THREAD_SELF off the CPU it's on migrates it before the
// call returns. New threads inherit their creator's mask; a new program
// may run anywhere.
#define GT_THREAD_AFFINITY 3   // gt_thread_query: the current mask
#define GT_THREAD_ON_CPU 4     // gt_thread_query: CPU it runs on, -1 if none
#define GT_THREAD_TASK_INDEX 5 // gt_thread_query: its task index (gt_handle_grant's target)
#define GT_CPU_ANY 0xFFFFFFFFu

static __attribute__((unused)) bool gt_thread_set_affinity(int handle, uint32_t cpu_mask) {
    return gt_syscall(131, (uint64_t) (int64_t) handle, cpu_mask, 0) == 0;
}

static __attribute__((unused)) int gt_cpu_count(void) {
    return (int) gt_syscall(132, 0, 0, 0);
}

// The CPU executing this call - may change at any preemption.
static __attribute__((unused)) int gt_current_cpu(void) {
    return (int) gt_syscall(132, 1, 0, 0);
}

// Timer ticks taken by all CPUs together since boot - a process's
// cpu_ticks delta over this delta is its share of the whole machine.
static __attribute__((unused)) uint64_t gt_cpu_total_ticks(void) {
    return gt_syscall(132, 3, 0, 0);
}

// Timer ticks CPU `cpu` alone took since boot (CPU 0's are the 100Hz PIT
// ticks, i.e. uptime), and how many of them found it halted with nothing
// to run. Load over an interval = 1 - idle delta / ticks delta.
static __attribute__((unused)) uint64_t gt_cpu_ticks(int cpu) {
    return gt_syscall(132, 4, (uint64_t) cpu, 0);
}

static __attribute__((unused)) uint64_t gt_cpu_idle_ticks(int cpu) {
    return gt_syscall(132, 5, (uint64_t) cpu, 0);
}
