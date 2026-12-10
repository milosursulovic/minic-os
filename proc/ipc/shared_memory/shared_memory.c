#include "shared_memory.h"
#include "../../../kernel/mm/frames/frames.h"
#include "../../../kernel/mm/paging/paging.h"
#include "../object/object.h"

shared_region g_shared_regions[SHM_SLOTS];

// Save/restore IF - same established pattern kernel/mm/frames/frames.c's
// alloc_frame() uses, for the identical bug class
// ([[project_mouse_keyboard_race_bug]]): find_free_slot()-then-mutate
// with no atomicity, so two callers racing a preemption in between could
// both claim the same slot.
static uint64_t disable_interrupts(void) {
    uint64_t saved_flags;
    __asm__ volatile("pushfq\n\tpop %0\n\tcli" : "=r"(saved_flags) : : "memory");
    return saved_flags;
}

static void restore_interrupts(uint64_t saved_flags) {
    __asm__ volatile("push %0\n\tpopfq" : : "r"(saved_flags) : "memory", "cc");
}

static int find_free_slot(void) {
    int i = 0;
    while (i < SHM_SLOTS) {
        if (!g_shared_regions[i].used) {
            return i;
        }
        i = i + 1;
    }
    return -1;
}

int alloc_shared_memory(uint32_t size) {
    uint32_t page_count = (size + 4095) / 4096;
    if (page_count == 0 || page_count > SHM_MAX_PAGES) {
        return -1;
    }
    uint64_t saved_flags = disable_interrupts();
    int slot = find_free_slot();
    if (slot < 0) {
        restore_interrupts(saved_flags);
        return -1;
    }
    g_shared_regions[slot].used = true;  // claim now, before releasing IF - fill in below

    uint32_t p = 0;
    while (p < page_count) {
        uint8_t* frame = (uint8_t*) alloc_frame();
        if (frame == NULL) {
            while (p > 0) {
                p = p - 1;
                free_frame(g_shared_regions[slot].frames[p]);
            }
            g_shared_regions[slot].used = false;
            restore_interrupts(saved_flags);
            return -1;
        }
        for (uint32_t b = 0; b < 4096; b++) {
            frame[b] = 0;  // a previous owner's bytes must not reach the process
        }
        g_shared_regions[slot].frames[p] = frame;
        p = p + 1;
    }
    g_shared_regions[slot].page_count = page_count;
    g_shared_regions[slot].mappings = 0;
    restore_interrupts(saved_flags);
    return slot;
}

// Slot of the region frame belongs to, or -1.
static int region_of(void* frame) {
    for (int i = 0; i < SHM_SLOTS; i++) {
        if (g_shared_regions[i].used) {
            for (uint32_t p = 0; p < g_shared_regions[i].page_count; p++) {
                if (g_shared_regions[i].frames[p] == frame) {
                    return i;
                }
            }
        }
    }
    return -1;
}

// The region's frames go back to the allocator once no address space maps
// any of them and no SharedMemory object (no handle) refers to it - until
// then a process can still map it, or still uses it.
static void free_if_unused(int slot) {
    shared_region* r = &g_shared_regions[slot];
    if (!r->used || r->mappings != 0) {
        return;
    }
    for (int i = 0; i < OBJECT_SLOTS; i++) {
        if (g_objects[i].used && g_objects[i].type == OBJ_SHARED_MEMORY && g_objects[i].data_index == slot) {
            return;
        }
    }
    for (uint32_t p = 0; p < r->page_count; p++) {
        free_frame(r->frames[p]);
    }
    r->used = false;
}

bool shared_memory_map(int index, uint64_t cr3, uint64_t vaddr) {
    shared_region* r = &g_shared_regions[index];
    if (!user_pages_ok(vaddr, (uint64_t) r->page_count * 4096)) {
        return false;  // vaddr comes straight from a process
    }
    // Never over an existing page: its frame would be dropped unaccounted.
    for (uint32_t p = 0; p < r->page_count; p++) {
        if (translate_in(cr3, vaddr + (uint64_t) p * 4096) != 0) {
            return false;
        }
    }
    uint64_t saved_flags = disable_interrupts();
    for (uint32_t p = 0; p < r->page_count; p++) {
        if (!map_page_in(cr3, vaddr + (uint64_t) p * 4096, (uint64_t) r->frames[p], 0x06)) {
            restore_interrupts(saved_flags);
            return false;  // the pages mapped so far stay mapped and counted
        }
        r->mappings = r->mappings + 1;
    }
    restore_interrupts(saved_flags);
    return true;
}

// Real bug found 2026-09-08 (Faza I point 8's cross-process round-trip
// proof): kernel/mm/paging/paging.c's free_address_space() used to free
// EVERY frame it found mapped in the exiting process's own page tables,
// with no concept of "this one is borrowed, not owned" - a process that
// merely had a SharedMemory frame mapped would free it out from under
// every OTHER process still using it the moment it exited. Unmapping now
// goes through shared_memory_page_unmapped(), which keeps the frame until
// the region's last mapping and last handle are gone.
bool shared_memory_owns_frame(void* frame) {
    return region_of(frame) >= 0;
}

bool shared_memory_page_mapped(void* frame) {
    uint64_t saved_flags = disable_interrupts();
    int slot = region_of(frame);
    if (slot >= 0) {
        g_shared_regions[slot].mappings = g_shared_regions[slot].mappings + 1;
    }
    restore_interrupts(saved_flags);
    return slot >= 0;
}

bool shared_memory_page_unmapped(void* frame) {
    uint64_t saved_flags = disable_interrupts();
    int slot = region_of(frame);
    if (slot >= 0) {
        g_shared_regions[slot].mappings = g_shared_regions[slot].mappings - 1;
        free_if_unused(slot);
    }
    restore_interrupts(saved_flags);
    return slot >= 0;
}

void shared_memory_object_freed(int slot) {
    if (slot < 0 || slot >= SHM_SLOTS) {
        return;
    }
    uint64_t saved_flags = disable_interrupts();
    free_if_unused(slot);
    restore_interrupts(saved_flags);
}
