#include "memory.h"
#include "../../sched/task.h"
#include "../../mm/mmap/mmap.h"

// Always the caller's own address space - a process can't map, unmap or
// reprotect memory in another process.
bool syscall_memory(u64 num, u64 a1, u64 a2, u64 a3, u64* result) {
    int caller_process = g_tasks[g_current_task].process_index;
    if (num == 111) {
        // mem_map(length, prot) -> base address, or -1
        u64 base = mem_map(caller_process, a1, a2);
        *result = base != 0 ? base : (u64) -1;
        return true;
    }
    if (num == 112) {
        // mem_unmap(base, length) -> 0 / -1
        *result = mem_unmap(caller_process, a1, a2) ? 0 : (u64) -1;
        return true;
    }
    if (num == 113) {
        // mem_protect(base, length, prot) -> 0 / -1
        *result = mem_protect(caller_process, a1, a2, a3) ? 0 : (u64) -1;
        return true;
    }
    return false;
}
