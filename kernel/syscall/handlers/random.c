#include "random.h"
#include "../../sched/task.h"
#include "../../mm/cow/cow.h"
#include "../../mm/mmap/mmap.h"
#include "../../mm/paging/paging.h"
#include "../../mm/ustack/ustack.h"
#include "../../security/random/random.h"

#define RANDOM_MAX_REQUEST 65536  // per call: the DRBG runs with interrupts off

#define PTE_WRITABLE 0x2
#define PTE_USER 0x4

// Every page of [addr, addr + len) must be the caller's own, user-
// accessible and writable - a not-yet-mapped page of its growable stack
// is mapped here, and a copy-on-write page after fork counts as writable
// when its region allows writes: the write below faults (CR0.WP) and the
// page-fault handler gives it a private copy. Anything else gets -1
// instead of the process being killed by the kernel's own write faulting.
static bool user_buffer_writable(uint64_t addr, uint64_t len) {
    if (len == 0) {
        return true;
    }
    if (addr < USER_SPACE_LOW || addr >= USER_SPACE_HIGH || len > USER_SPACE_HIGH - addr) {
        return false;
    }
    task* t = &g_tasks[g_current_task];
    uint64_t page = addr & ~0xFFFull;
    uint64_t end = addr + len;
    while (page < end) {
        if (translate_in(t->cr3, page) == 0
            && ustack_fault(t->process_index, t->cr3, page) != USTACK_FAULT_MAPPED) {
            return false;
        }
        uint64_t flags = pte_flags_in(t->cr3, page);
        if ((flags & PTE_USER) == 0) {
            return false;
        }
        if ((flags & PTE_WRITABLE) == 0) {
            void* frame = (void*) (translate_in(t->cr3, page) & ~0xFFFull);
            bool write_allowed = false;
            if (cow_is_shared(frame)) {
                mem_cow_flags(t->process_index, page, flags, &write_allowed);
            }
            if (!write_allowed) {
                return false;
            }
        }
        page += 4096;
    }
    return true;
}

bool syscall_random(uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t* result) {
    (void) a3;
    if (num != 176) {
        return false;
    }
    // random(buf, len) -> len, or -1 for a bad buffer or len > 64KB.
    if (a2 > RANDOM_MAX_REQUEST || !user_buffer_writable(a1, a2)) {
        *result = (uint64_t) -1;
        return true;
    }
    random_bytes((void*) a1, a2);
    *result = a2;
    return true;
}
