// User stacks that grow on demand - see ustack.h.

#include "ustack.h"
#include "../frames/frames.h"
#include "../paging/paging.h"
#include "../../../proc/process.h"

static bool map_zeroed_page(uint64_t cr3, uint64_t page) {
    uint8_t* frame = (uint8_t*) alloc_frame();
    if (frame == NULL) {
        return false;
    }
    for (uint32_t i = 0; i < 4096; i++) {
        frame[i] = 0;  // fresh frames aren't zeroed; a stack must not leak old data
    }
    if (!map_page_in(cr3, page, (uint64_t) frame, 0x06 | PAGE_NX)) {  // writable + user, never executable
        free_frame(frame);
        return false;
    }
    return true;
}

bool ustack_map_top(uint64_t cr3, uint64_t top_page) {
    return map_zeroed_page(cr3, top_page);
}

int ustack_thread_slot_alloc(int process_index) {
    process* p = &g_processes[process_index];
    for (int slot = 0; slot < USTACK_THREAD_SLOTS; slot++) {
        if ((p->ustack_thread_slots & (1ULL << slot)) == 0) {
            p->ustack_thread_slots |= 1ULL << slot;
            return slot;
        }
    }
    return -1;
}

// A freed slot keeps the pages it grew: the next thread given the slot
// reuses them, and they go with the address space at process exit.
void ustack_thread_slot_free(int process_index, int slot) {
    if (process_index >= 0 && slot >= 0 && slot < USTACK_THREAD_SLOTS) {
        g_processes[process_index].ustack_thread_slots &= ~(1ULL << slot);
    }
}

static uint64_t thread_reserve_low(int slot) {
    return USTACK_MAIN_LOW - (uint64_t) (slot + 1) * USTACK_THREAD_RESERVE;
}

uint64_t ustack_thread_top_page(int slot) {
    return thread_reserve_low(slot) + USTACK_THREAD_RESERVE - 4096;
}

// [low, low + size): page `low` is the guard, the rest may grow.
static int classify(uint64_t addr, uint64_t low, uint64_t size) {
    if (addr < low || addr >= low + size) {
        return USTACK_FAULT_NONE;
    }
    return addr < low + 4096 ? USTACK_FAULT_GUARD : USTACK_FAULT_MAPPED;
}

int ustack_fault(int process_index, uint64_t cr3, uint64_t addr) {
    if (process_index < 0) {
        return USTACK_FAULT_NONE;
    }
    process* p = &g_processes[process_index];
    int kind = USTACK_FAULT_NONE;
    if (p->ustack_main) {
        kind = classify(addr, USTACK_MAIN_LOW, USTACK_MAIN_RESERVE);
    }
    if (kind == USTACK_FAULT_NONE && addr < USTACK_MAIN_LOW) {
        uint64_t below = USTACK_MAIN_LOW - addr - 1;
        int slot = (int) (below / USTACK_THREAD_RESERVE);
        if (slot < USTACK_THREAD_SLOTS && (p->ustack_thread_slots & (1ULL << slot)) != 0) {
            kind = classify(addr, thread_reserve_low(slot), USTACK_THREAD_RESERVE);
        }
    }
    if (kind != USTACK_FAULT_MAPPED) {
        return kind;
    }
    uint64_t page = addr & ~((uint64_t) 0xFFF);
    if (translate_in(cr3, page) != 0) {
        return USTACK_FAULT_MAPPED;  // another thread of this process mapped it first
    }
    return map_zeroed_page(cr3, page) ? USTACK_FAULT_MAPPED : USTACK_FAULT_NONE;
}
