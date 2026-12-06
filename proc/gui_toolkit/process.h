#pragma once
#include "core.h"

// Real high-level Process.spawn()/.wait() native API (Faza I point 3,
// item 9) - consolidates what ring3prog.c's own local process/
// process_handle structs + do_syscall wrappers already do inline into
// one real, reusable module, matching every other subsystem's own gt_
// wrapper here. Existing ring3prog.c call sites keep their own local
// copies untouched (already working) - this is a new, additive module
// for new code to use.

// Spawns a program already installed on disk (wraps syscall 6). Returns
// the new task_index, or -1 on failure.
static __attribute__((unused)) int gt_process_spawn(const char* path, uint64_t load_vaddr, uint64_t stack_vaddr) {
    uint64_t result = gt_syscall(6, (uint64_t) path, load_vaddr, stack_vaddr);
    return result == (uint64_t) -1 ? -1 : (int) result;
}

// Opens a real handle to another task's owning process (wraps syscall
// 10) - rights is a RIGHT_* bitmask (proc/ipc/object/object.h); only
// RIGHT_QUERY is meaningful for a Process object today. Returns the new
// handle index, or -1.
static __attribute__((unused)) int gt_process_open(int task_index, int rights) {
    uint64_t result = gt_syscall(10, (uint64_t) task_index, (uint64_t) rights, 0);
    return result == (uint64_t) -1 ? -1 : (int) result;
}

// Returns the target's own task_index if it's still running, or -1 if
// it has exited (or the handle lacks RIGHT_QUERY) - wraps syscall 3.
static __attribute__((unused)) uint64_t gt_process_query(int handle) {
    return gt_syscall(3, (uint64_t) handle, 0, 0);
}

// Real blocking wait (this item's own new capability, syscall 96) -
// blocks until the target process actually exits, same cooperative
// busy-yield shape kernel/sched/task.c's own thread_join() already
// established for threads. Needs a handle with RIGHT_QUERY (same
// rights gt_process_query() needs) - returns false if the handle itself
// is invalid/lacks rights, true once the wait completes.
static __attribute__((unused)) bool gt_process_wait(int handle) {
    return gt_syscall(96, (uint64_t) handle, 0, 0) != (uint64_t) -1;
}

// Per-process environment (Faza I point 3, syscalls 108-110) - KEY=VALUE
// strings, the caller's own only. A child created by spawn or fork starts
// with a copy of its parent's environment. Keys: 1-31 chars, no '=';
// values: up to 95 chars; at most 16 variables.

// Copies key's value into out; returns its length, or -1 if unset or it
// doesn't fit in out_len.
static __attribute__((unused)) int gt_env_get(const char* key, char* out, uint32_t out_len) {
    return (int) gt_syscall(108, (uint64_t) key, (uint64_t) out, out_len);
}

static __attribute__((unused)) bool gt_env_set(const char* key, const char* value) {
    return gt_syscall(109, (uint64_t) key, (uint64_t) value, 0) == 0;
}

static __attribute__((unused)) bool gt_env_unset(const char* key) {
    return gt_syscall(109, (uint64_t) key, 0, 0) == 0;
}

// The index-th variable as "KEY=VALUE"; returns its length, or -1 past
// the last one. Iterate index = 0, 1, ... until -1.
static __attribute__((unused)) int gt_env_entry(int index, char* out, uint32_t out_len) {
    return (int) gt_syscall(110, (uint64_t) index, (uint64_t) out, out_len);
}

// One process as Task Manager sees it (syscall 146) - mirrors
// kernel/syscall/handlers/process.c's process_info_out field for field.
#define GT_PROCESS_NAME_MAX 16
#define GT_PROCESS_RUNNING 0
#define GT_PROCESS_READY 1
#define GT_PROCESS_WAITING 2

typedef struct __attribute__((packed)) {
    uint32_t pid;
    uint8_t uid;
    uint8_t state;      // GT_PROCESS_*
    uint8_t sandboxed;
    uint8_t critical;   // init / desktop: gt_process_kill refuses
    uint8_t service;    // owned by the service manager
    uint8_t reserved;
    uint16_t threads;
    uint32_t pages;     // resident 4KB pages of its own
    uint64_t cpu_ticks; // timer ticks its threads ran, all CPUs
    char name[GT_PROCESS_NAME_MAX];
} gt_process_info;

// Process table slot `slot`: 1 = in use (*out filled), 0 = free slot,
// -1 = past the last slot.
static __attribute__((unused)) int gt_process_info_at(int slot, gt_process_info* out) {
    return (int) (int64_t) gt_syscall(146, (uint64_t) slot, (uint64_t) out, 0);
}

#define GT_KILL_OK 0
#define GT_KILL_NO_PROCESS (-1)
#define GT_KILL_CRITICAL (-2)
#define GT_KILL_SERVICE (-3)
#define GT_KILL_NOT_PERMITTED (-4)
#define GT_KILL_SELF (-5)

// Ends the process with this pid - a GT_KILL_* result.
static __attribute__((unused)) int gt_process_kill(uint32_t pid) {
    return (int) (int64_t) gt_syscall(147, (uint64_t) pid, 0, 0);
}
