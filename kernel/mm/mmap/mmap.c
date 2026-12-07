// Memory.map (Faza I point 4) - see mmap.h.

#include "mmap.h"
#include "../frames/frames.h"
#include "../paging/paging.h"
#include "../cow/cow.h"
#include "../../../proc/process.h"
#include "../../../proc/ipc/shared_memory/shared_memory.h"

// Same IF save/restore pattern as kernel/sched/task.c: the region table is
// shared by every thread of a process, so picking a slot + address range
// must not be interleaved with another thread doing the same.
static uint64_t disable_interrupts(void) {
    uint64_t saved_flags;
    __asm__ volatile("pushfq\n\tpop %0\n\tcli" : "=r"(saved_flags) : : "memory");
    return saved_flags;
}

static void restore_interrupts(uint64_t saved_flags) {
    __asm__ volatile("push %0\n\tpopfq" : : "r"(saved_flags) : "memory", "cc");
}

static bool valid_process(int process_index) {
    return process_index >= 0 && process_index < MAX_PROCESSES && g_processes[process_index].used;
}

// READ is mandatory: x86 paging can't express a present-but-unreadable page.
static bool valid_prot(uint64_t prot) {
    return (prot & ~((uint64_t) (MEM_PROT_READ | MEM_PROT_WRITE | MEM_PROT_EXEC))) == 0
        && (prot & MEM_PROT_READ) != 0;
}

static uint64_t pte_flags(uint64_t prot) {
    uint64_t flags = 0x04;  // user
    if ((prot & MEM_PROT_WRITE) != 0) {
        flags = flags | 0x02;
    }
    if ((prot & MEM_PROT_EXEC) == 0) {
        flags = flags | PAGE_NX;
    }
    return flags;
}

static uint32_t length_to_pages(uint64_t length) {
    if (length == 0 || length > (uint64_t) MEM_MAP_MAX_PAGES * 4096) {
        return 0;
    }
    return (uint32_t) ((length + 4095) / 4096);
}

static mem_region* find_region(int process_index, uint64_t base, uint64_t length) {
    uint32_t pages = length_to_pages(length);
    if (pages == 0) {
        return NULL;
    }
    int i = 0;
    while (i < MEM_MAX_REGIONS) {
        mem_region* r = &g_processes[process_index].regions[i];
        if (r->used && r->base == base && r->pages == pages) {
            return r;
        }
        i = i + 1;
    }
    return NULL;
}

void mem_regions_reset(int process_index) {
    int i = 0;
    while (i < MEM_MAX_REGIONS) {
        g_processes[process_index].regions[i].used = false;
        i = i + 1;
    }
}

// The pages themselves were already shared copy-on-write by
// clone_address_space_cow(); only the bookkeeping needs copying.
void mem_regions_copy(int child_process, int parent_process) {
    int i = 0;
    while (i < MEM_MAX_REGIONS) {
        g_processes[child_process].regions[i] = g_processes[parent_process].regions[i];
        i = i + 1;
    }
}

// First fit: lowest address in the window where `pages` pages overlap no
// existing region AND nothing else is mapped (an explicit shm_map() could
// have placed a page here - never silently overwrite it). 0 = no room.
static uint64_t find_free_range(int process_index, uint32_t pages) {
    uint64_t cr3 = g_processes[process_index].cr3;
    uint64_t size = (uint64_t) pages * 4096;
    uint64_t candidate = MEM_MAP_BASE;
    while (candidate + size <= MEM_MAP_END) {
        bool moved = false;
        int i = 0;
        while (i < MEM_MAX_REGIONS && !moved) {
            mem_region* r = &g_processes[process_index].regions[i];
            uint64_t r_end = r->base + (uint64_t) r->pages * 4096;
            if (r->used && candidate < r_end && r->base < candidate + size) {
                candidate = r_end;
                moved = true;
            }
            i = i + 1;
        }
        uint64_t offset = 0;
        while (!moved && offset < size) {
            if (translate_in(cr3, candidate + offset) != 0) {
                candidate = candidate + offset + 4096;
                moved = true;
            }
            offset = offset + 4096;
        }
        if (!moved) {
            return candidate;
        }
    }
    return 0;
}

static void release_page(uint64_t cr3, uint64_t vaddr) {
    uint64_t paddr = unmap_page_in(cr3, vaddr);
    if (paddr == 0) {
        return;
    }
    void* frame = (void*) paddr;
    // Same order and reasoning as free_address_space(): cow_should_free()
    // always runs (it drops a COW refcount even when the answer is no).
    if (cow_should_free(frame) && !shared_memory_owns_frame(frame)) {
        free_frame(frame);
    }
}

uint64_t mem_map(int process_index, uint64_t length, uint64_t prot) {
    uint32_t pages = length_to_pages(length);
    if (!valid_process(process_index) || pages == 0 || !valid_prot(prot)) {
        return 0;
    }

    // Reserve slot + range atomically; populate afterwards with interrupts
    // back on (zeroing up to 64MB is too long to hold IRQs off for).
    uint64_t saved_flags = disable_interrupts();
    mem_region* region = NULL;
    int i = 0;
    while (i < MEM_MAX_REGIONS && region == NULL) {
        if (!g_processes[process_index].regions[i].used) {
            region = &g_processes[process_index].regions[i];
        }
        i = i + 1;
    }
    uint64_t base = region != NULL ? find_free_range(process_index, pages) : 0;
    if (base == 0) {
        restore_interrupts(saved_flags);
        return 0;
    }
    region->used = true;
    region->base = base;
    region->pages = pages;
    region->prot = (uint8_t) prot;
    restore_interrupts(saved_flags);

    uint64_t cr3 = g_processes[process_index].cr3;
    uint64_t flags = pte_flags(prot);
    uint32_t mapped = 0;
    while (mapped < pages) {
        uint8_t* frame = (uint8_t*) alloc_frame();
        if (frame == NULL) {
            break;
        }
        uint32_t b = 0;
        while (b < 4096) {
            frame[b] = 0;
            b = b + 1;
        }
        if (!map_page_in(cr3, base + (uint64_t) mapped * 4096, (uint64_t) frame, flags)) {
            free_frame(frame);
            break;
        }
        mapped = mapped + 1;
    }
    if (mapped < pages) {
        while (mapped > 0) {
            mapped = mapped - 1;
            release_page(cr3, base + (uint64_t) mapped * 4096);
        }
        region->used = false;
        return 0;
    }
    return base;
}

bool mem_unmap(int process_index, uint64_t base, uint64_t length) {
    if (!valid_process(process_index)) {
        return false;
    }
    uint64_t saved_flags = disable_interrupts();
    mem_region* region = find_region(process_index, base, length);
    if (region == NULL) {
        restore_interrupts(saved_flags);
        return false;
    }
    uint32_t pages = region->pages;
    region->used = false;  // claimed: a concurrent unmap of the same region now fails
    restore_interrupts(saved_flags);

    uint64_t cr3 = g_processes[process_index].cr3;
    uint32_t p = 0;
    while (p < pages) {
        release_page(cr3, base + (uint64_t) p * 4096);
        p = p + 1;
    }
    return true;
}

bool mem_protect(int process_index, uint64_t base, uint64_t length, uint64_t prot) {
    if (!valid_process(process_index) || !valid_prot(prot)) {
        return false;
    }
    uint64_t saved_flags = disable_interrupts();
    mem_region* region = find_region(process_index, base, length);
    if (region == NULL) {
        restore_interrupts(saved_flags);
        return false;
    }
    uint64_t cr3 = g_processes[process_index].cr3;
    uint64_t flags = pte_flags(prot);
    uint32_t p = 0;
    while (p < region->pages) {
        uint64_t vaddr = base + (uint64_t) p * 4096;
        uint64_t paddr = translate_in(cr3, vaddr) & ~((uint64_t) 0xFFF);
        // A page still COW-shared with a fork()ed relative must stay
        // read-only even when the region becomes writable - the first
        // write then takes the COW fault path, which gives it a private
        // copy using this region's protection (mem_cow_flags()).
        uint64_t page_flags = flags;
        if (cow_is_shared((void*) paddr)) {
            page_flags = page_flags & ~((uint64_t) 0x02);
        }
        map_page_in(cr3, vaddr, paddr, page_flags);  // existing tables: cannot fail
        p = p + 1;
    }
    region->prot = (uint8_t) prot;
    restore_interrupts(saved_flags);
    return true;
}

uint64_t mem_cow_flags(int process_index, uint64_t vaddr, uint64_t old_pte_flags, bool* write_allowed) {
    *write_allowed = true;
    uint64_t outside_region_flags = 0x06 | (old_pte_flags & PAGE_NX);
    if (!valid_process(process_index)) {
        return outside_region_flags;
    }
    int i = 0;
    while (i < MEM_MAX_REGIONS) {
        mem_region* r = &g_processes[process_index].regions[i];
        if (r->used && vaddr >= r->base && vaddr < r->base + (uint64_t) r->pages * 4096) {
            *write_allowed = (r->prot & MEM_PROT_WRITE) != 0;
            return pte_flags(r->prot);
        }
        i = i + 1;
    }
    return outside_region_flags;
}
