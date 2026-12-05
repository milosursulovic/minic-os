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
static u64 disable_interrupts(void) {
    u64 saved_flags;
    __asm__ volatile("pushfq\n\tpop %0\n\tcli" : "=r"(saved_flags) : : "memory");
    return saved_flags;
}

static void restore_interrupts(u64 saved_flags) {
    __asm__ volatile("push %0\n\tpopfq" : : "r"(saved_flags) : "memory", "cc");
}

static bool valid_process(int process_index) {
    return process_index >= 0 && process_index < MAX_PROCESSES && g_processes[process_index].used;
}

// READ is mandatory: x86 paging can't express a present-but-unreadable page.
static bool valid_prot(u64 prot) {
    return (prot & ~((u64) (MEM_PROT_READ | MEM_PROT_WRITE | MEM_PROT_EXEC))) == 0
        && (prot & MEM_PROT_READ) != 0;
}

static u64 pte_flags(u64 prot) {
    u64 flags = 0x04;  // user
    if ((prot & MEM_PROT_WRITE) != 0) {
        flags = flags | 0x02;
    }
    if ((prot & MEM_PROT_EXEC) == 0) {
        flags = flags | PAGE_NX;
    }
    return flags;
}

static u32 length_to_pages(u64 length) {
    if (length == 0 || length > (u64) MEM_MAP_MAX_PAGES * 4096) {
        return 0;
    }
    return (u32) ((length + 4095) / 4096);
}

static mem_region* find_region(int process_index, u64 base, u64 length) {
    u32 pages = length_to_pages(length);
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
static u64 find_free_range(int process_index, u32 pages) {
    u64 cr3 = g_processes[process_index].cr3;
    u64 size = (u64) pages * 4096;
    u64 candidate = MEM_MAP_BASE;
    while (candidate + size <= MEM_MAP_END) {
        bool moved = false;
        int i = 0;
        while (i < MEM_MAX_REGIONS && !moved) {
            mem_region* r = &g_processes[process_index].regions[i];
            u64 r_end = r->base + (u64) r->pages * 4096;
            if (r->used && candidate < r_end && r->base < candidate + size) {
                candidate = r_end;
                moved = true;
            }
            i = i + 1;
        }
        u64 offset = 0;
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

static void release_page(u64 cr3, u64 vaddr) {
    u64 paddr = unmap_page_in(cr3, vaddr);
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

u64 mem_map(int process_index, u64 length, u64 prot) {
    u32 pages = length_to_pages(length);
    if (!valid_process(process_index) || pages == 0 || !valid_prot(prot)) {
        return 0;
    }

    // Reserve slot + range atomically; populate afterwards with interrupts
    // back on (zeroing up to 4MB is too long to hold IRQs off for).
    u64 saved_flags = disable_interrupts();
    mem_region* region = NULL;
    int i = 0;
    while (i < MEM_MAX_REGIONS && region == NULL) {
        if (!g_processes[process_index].regions[i].used) {
            region = &g_processes[process_index].regions[i];
        }
        i = i + 1;
    }
    u64 base = region != NULL ? find_free_range(process_index, pages) : 0;
    if (base == 0) {
        restore_interrupts(saved_flags);
        return 0;
    }
    region->used = true;
    region->base = base;
    region->pages = pages;
    region->prot = (u8) prot;
    restore_interrupts(saved_flags);

    u64 cr3 = g_processes[process_index].cr3;
    u64 flags = pte_flags(prot);
    u32 mapped = 0;
    while (mapped < pages) {
        u8* frame = (u8*) alloc_frame();
        if (frame == NULL) {
            break;
        }
        u32 b = 0;
        while (b < 4096) {
            frame[b] = 0;
            b = b + 1;
        }
        if (!map_page_in(cr3, base + (u64) mapped * 4096, (u64) frame, flags)) {
            free_frame(frame);
            break;
        }
        mapped = mapped + 1;
    }
    if (mapped < pages) {
        while (mapped > 0) {
            mapped = mapped - 1;
            release_page(cr3, base + (u64) mapped * 4096);
        }
        region->used = false;
        return 0;
    }
    return base;
}

bool mem_unmap(int process_index, u64 base, u64 length) {
    if (!valid_process(process_index)) {
        return false;
    }
    u64 saved_flags = disable_interrupts();
    mem_region* region = find_region(process_index, base, length);
    if (region == NULL) {
        restore_interrupts(saved_flags);
        return false;
    }
    u32 pages = region->pages;
    region->used = false;  // claimed: a concurrent unmap of the same region now fails
    restore_interrupts(saved_flags);

    u64 cr3 = g_processes[process_index].cr3;
    u32 p = 0;
    while (p < pages) {
        release_page(cr3, base + (u64) p * 4096);
        p = p + 1;
    }
    return true;
}

bool mem_protect(int process_index, u64 base, u64 length, u64 prot) {
    if (!valid_process(process_index) || !valid_prot(prot)) {
        return false;
    }
    u64 saved_flags = disable_interrupts();
    mem_region* region = find_region(process_index, base, length);
    if (region == NULL) {
        restore_interrupts(saved_flags);
        return false;
    }
    u64 cr3 = g_processes[process_index].cr3;
    u64 flags = pte_flags(prot);
    u32 p = 0;
    while (p < region->pages) {
        u64 vaddr = base + (u64) p * 4096;
        u64 paddr = translate_in(cr3, vaddr) & ~((u64) 0xFFF);
        // A page still COW-shared with a fork()ed relative must stay
        // read-only even when the region becomes writable - the first
        // write then takes the COW fault path, which gives it a private
        // copy using this region's protection (mem_cow_flags()).
        u64 page_flags = flags;
        if (cow_is_shared((void*) paddr)) {
            page_flags = page_flags & ~((u64) 0x02);
        }
        map_page_in(cr3, vaddr, paddr, page_flags);  // existing tables: cannot fail
        p = p + 1;
    }
    region->prot = (u8) prot;
    restore_interrupts(saved_flags);
    return true;
}

u64 mem_cow_flags(int process_index, u64 vaddr, u64 old_pte_flags, bool* write_allowed) {
    *write_allowed = true;
    u64 outside_region_flags = 0x06 | (old_pte_flags & PAGE_NX);
    if (!valid_process(process_index)) {
        return outside_region_flags;
    }
    int i = 0;
    while (i < MEM_MAX_REGIONS) {
        mem_region* r = &g_processes[process_index].regions[i];
        if (r->used && vaddr >= r->base && vaddr < r->base + (u64) r->pages * 4096) {
            *write_allowed = (r->prot & MEM_PROT_WRITE) != 0;
            return pte_flags(r->prot);
        }
        i = i + 1;
    }
    return outside_region_flags;
}
