#include "random.h"
#include "../../sched/task.h"
#include "../../mm/paging/paging.h"
#include "../../mm/ustack/ustack.h"
#include "../../security/random/random.h"

#define RANDOM_MAX_REQUEST 65536  // per call: the DRBG runs with interrupts off
#define USER_PRIVATE_LOW 0x80000000ull
#define USER_PRIVATE_HIGH 0x0000800000000000ull

#define PTE_WRITABLE 0x2
#define PTE_USER 0x4

// Every page of [addr, addr + len) must be the caller's own, user-
// accessible and writable - or a not-yet-mapped page of its growable
// stack, mapped here. A read-only page (including a copy-on-write one
// after fork) is refused: the kernel runs with CR0.WP clear, so writing
// it would silently land in a frame another process still shares.
static bool user_buffer_writable(uint64_t addr, uint64_t len) {
    if (len == 0) {
        return true;
    }
    if (addr < USER_PRIVATE_LOW || addr >= USER_PRIVATE_HIGH || len > USER_PRIVATE_HIGH - addr) {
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
        if ((flags & (PTE_WRITABLE | PTE_USER)) != (PTE_WRITABLE | PTE_USER)) {
            return false;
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
