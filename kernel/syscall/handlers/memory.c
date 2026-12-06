#include "memory.h"
#include "../../sched/task.h"
#include "../../mm/mmap/mmap.h"

// Always the caller's own address space - a process can't map, unmap or
// reprotect memory in another process.
bool syscall_memory(uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t* result) {
    int caller_process = g_tasks[g_current_task].process_index;
    if (num == 111) {
        // mem_map(length, prot) -> base address, or -1
        uint64_t base = mem_map(caller_process, a1, a2);
        *result = base != 0 ? base : (uint64_t) -1;
        return true;
    }
    if (num == 112) {
        // mem_unmap(base, length) -> 0 / -1
        *result = mem_unmap(caller_process, a1, a2) ? 0 : (uint64_t) -1;
        return true;
    }
    if (num == 113) {
        // mem_protect(base, length, prot) -> 0 / -1
        *result = mem_protect(caller_process, a1, a2, a3) ? 0 : (uint64_t) -1;
        return true;
    }
    return false;
}
