// PML4/PDPT/PD/PT walking and creation, using frames.c to supply table pages.
// All touched physical addresses are within boot.s's identity-mapped first
// 1GB, so tables can be edited via plain pointer dereference.
//
// Limitation: map_page() must not target a vaddr inside boot.s's static 1GB
// identity map (PDPT index 0) - those PD entries are 2MB huge pages (PS bit
// set), and walking past one as a PT pointer reads garbage.

#include "paging.h"
#include "../frames/frames.h"
#include "../cow/cow.h"
#include "../../../proc/ipc/shared_memory/shared_memory.h"
#include "../../smp/smp.h"

uint64_t g_pml4_phys;

void read_pml4(void) {
    __asm__ volatile("mov %%cr3, %0" : "=r"(g_pml4_phys));
}

static void invalidate_page(uint64_t vaddr) {
    __asm__ volatile("invlpg (%0)" : : "r"(vaddr) : "memory");
}

static void zero_page(void* p) {
    uint64_t* words = (uint64_t*) p;
    uint32_t i = 0;
    while (i < 512) {
        words[i] = 0;
        i = i + 1;
    }
}

// Allocates and zeroes a fresh frame for this entry if not present yet.
static uint64_t* table_get_or_create(uint64_t* table, uint32_t index) {
    uint64_t entry = table[index];
    if ((entry & 1) == 0) {
        void* new_table = alloc_frame();
        if (new_table == NULL) {
            return NULL;
        }
        zero_page(new_table);
        // user bit here doesn't loosen protection - the CPU ANDs the user bit
        // across every level, so a supervisor-only leaf still blocks user access.
        table[index] = ((uint64_t) new_table) | 0x07;  // present + writable + user
        return (uint64_t*) new_table;
    }
    return (uint64_t*) (entry & ~((uint64_t) 0xFFF));
}

// Maps one 4KB page in an explicitly given address space, creating any
// missing PDPT/PD/PT tables. Works via plain pointer walk regardless of
// which CR3 is loaded, since table frames live in the shared identity map.
bool map_page_in(uint64_t pml4_phys, uint64_t vaddr, uint64_t paddr, uint64_t flags) {
    uint32_t i4 = (uint32_t) ((vaddr >> 39) & 0x1FF);
    uint32_t i3 = (uint32_t) ((vaddr >> 30) & 0x1FF);
    uint32_t i2 = (uint32_t) ((vaddr >> 21) & 0x1FF);
    uint32_t i1 = (uint32_t) ((vaddr >> 12) & 0x1FF);

    uint64_t* pml4 = (uint64_t*) pml4_phys;
    uint64_t* pdpt = table_get_or_create(pml4, i4);
    if (pdpt == NULL) {
        return false;
    }
    uint64_t* pd = table_get_or_create(pdpt, i3);
    if (pd == NULL) {
        return false;
    }
    uint64_t* pt = table_get_or_create(pd, i2);
    if (pt == NULL) {
        return false;
    }

    bool was_present = (pt[i1] & 1) != 0;
    pt[i1] = (paddr & ~((uint64_t) 0xFFF)) | (flags & (((uint64_t) 0xFFF) | PAGE_NX)) | 0x01;
    // Real bug found 2026-09-08 (Faza I point 8's cross-process SharedMemory
    // round-trip proof): this used to only invalidate when
    // `pml4_phys == g_pml4_phys` - but g_pml4_phys is a ONE-TIME boot
    // snapshot of the ORIGINAL kernel PML4 (set once in paging_init()),
    // never updated by load_cr3()'s own task-switch reloads - so it's
    // never equal to any real ring3 process's own cloned address space,
    // meaning invalidate_page() was silently skipped for every single
    // ring3 mapping call ever made. Symptom: a process mapping a
    // shared-memory frame it had never touched before could see stale
    // (observed: all-zero) content on its first READ even though the
    // SAME physical frame genuinely held real data written by another
    // process through its own mapping - a first WRITE through the new
    // mapping "self-healed" it (forces a fresh translation), masking the
    // bug for the much more common write-first access pattern. invlpg
    // only ever affects the CURRENTLY-loaded TLB, so calling it here
    // unconditionally (even while editing an address space that isn't
    // presently loaded) is always safe - worst case a harmless no-op.
    invalidate_page(vaddr);
    // A present entry rewritten (permissions narrowed, a copy-on-write
    // page made private...): other CPUs in this address space may still
    // cache the old one. A brand-new mapping needs nothing - x86 never
    // caches not-present entries.
    if (was_present) {
        smp_tlb_sync(pml4_phys);
    }
    return true;
}

bool map_page(uint64_t vaddr, uint64_t paddr, uint64_t flags) {
    return map_page_in(g_pml4_phys, vaddr, paddr, flags);
}

// Returns the physical address vaddr resolves to, or 0 if any level isn't present.
uint64_t translate_in(uint64_t pml4_phys, uint64_t vaddr) {
    uint32_t i4 = (uint32_t) ((vaddr >> 39) & 0x1FF);
    uint32_t i3 = (uint32_t) ((vaddr >> 30) & 0x1FF);
    uint32_t i2 = (uint32_t) ((vaddr >> 21) & 0x1FF);
    uint32_t i1 = (uint32_t) ((vaddr >> 12) & 0x1FF);

    uint64_t* pml4 = (uint64_t*) pml4_phys;
    if ((pml4[i4] & 1) == 0) {
        return 0;
    }
    uint64_t* pdpt = (uint64_t*) (pml4[i4] & ~((uint64_t) 0xFFF));
    if ((pdpt[i3] & 1) == 0) {
        return 0;
    }
    uint64_t* pd = (uint64_t*) (pdpt[i3] & ~((uint64_t) 0xFFF));
    if ((pd[i2] & 1) == 0) {
        return 0;
    }
    uint64_t* pt = (uint64_t*) (pd[i2] & ~((uint64_t) 0xFFF));
    if ((pt[i1] & 1) == 0) {
        return 0;
    }
    return (pt[i1] & ~(((uint64_t) 0xFFF) | PAGE_NX)) | (vaddr & 0xFFF);
}

uint64_t pte_flags_in(uint64_t pml4_phys, uint64_t vaddr) {
    if (translate_in(pml4_phys, vaddr) == 0) {
        return 0;
    }
    uint64_t* pml4 = (uint64_t*) pml4_phys;
    uint64_t* pdpt = (uint64_t*) (pml4[(vaddr >> 39) & 0x1FF] & ~((uint64_t) 0xFFF));
    uint64_t* pd = (uint64_t*) (pdpt[(vaddr >> 30) & 0x1FF] & ~((uint64_t) 0xFFF));
    uint64_t* pt = (uint64_t*) (pd[(vaddr >> 21) & 0x1FF] & ~((uint64_t) 0xFFF));
    return pt[(vaddr >> 12) & 0x1FF] & (((uint64_t) 0xFFF) | PAGE_NX);
}

// Clears one leaf mapping and returns the frame it pointed at (0 if the
// page wasn't mapped). Intermediate tables are left in place - they're
// reclaimed with the whole address space by free_address_space(). Freeing
// the returned frame (or not, if it's still shared) is the caller's call.
uint64_t unmap_page_in(uint64_t pml4_phys, uint64_t vaddr) {
    uint64_t paddr = translate_in(pml4_phys, vaddr);
    if (paddr == 0) {
        return 0;
    }
    uint64_t* pml4 = (uint64_t*) pml4_phys;
    uint64_t* pdpt = (uint64_t*) (pml4[(vaddr >> 39) & 0x1FF] & ~((uint64_t) 0xFFF));
    uint64_t* pd = (uint64_t*) (pdpt[(vaddr >> 30) & 0x1FF] & ~((uint64_t) 0xFFF));
    uint64_t* pt = (uint64_t*) (pd[(vaddr >> 21) & 0x1FF] & ~((uint64_t) 0xFFF));
    pt[(vaddr >> 12) & 0x1FF] = 0;
    invalidate_page(vaddr);  // unconditional - see map_page_in()'s own comment
    smp_tlb_sync(pml4_phys);
    return paddr & ~((uint64_t) 0xFFF);
}

// New PML4 sharing the kernel's PDPT[0] (identity map) and PDPT[1] (heap) as
// the same physical sub-tables. PDPT[2]+ (vaddr >= 0x80000000) is left not
// present - private per-process region, populated lazily by map_page_in().
uint64_t clone_address_space(void) {
    void* new_pml4_frame = alloc_frame();
    if (new_pml4_frame == NULL) {
        return 0;
    }
    void* new_pdpt_frame = alloc_frame();
    if (new_pdpt_frame == NULL) {
        return 0;
    }
    zero_page(new_pml4_frame);
    zero_page(new_pdpt_frame);

    uint64_t* kernel_pml4 = (uint64_t*) g_pml4_phys;
    uint64_t* kernel_pdpt = (uint64_t*) (kernel_pml4[0] & ~((uint64_t) 0xFFF));
    uint64_t* new_pdpt = (uint64_t*) new_pdpt_frame;
    // Strip the user bit on the shared kernel/heap entries - ring3 never needs
    // direct access there (syscalls raise CPL to 0 first). PML4[0] itself keeps
    // its user bit since it also covers this process's private region (PDPT[2]+),
    // which does need ring3 access; permission is the AND of every level.
    new_pdpt[0] = kernel_pdpt[0] & ~((uint64_t) 0x04);  // shared: static identity map
    new_pdpt[1] = kernel_pdpt[1] & ~((uint64_t) 0x04);  // shared: heap / dynamic-demo region

    uint64_t* new_pml4 = (uint64_t*) new_pml4_frame;
    new_pml4[0] = ((uint64_t) new_pdpt_frame) | 0x07;  // present + writable + user

    return (uint64_t) new_pml4_frame;
}

// Real copy-on-write fork() (Faza I point 4, item 8) - same triple-
// nested PDPT[2]+/PD/PT walk shape as free_address_space() below, but
// instead of freeing each present leaf, demotes the PARENT's own
// mapping to read-only and maps the exact same frame read-only into the
// child at the same reconstructed vaddr, then registers it with
// cow_track(). map_page_in() is reused as-is for both sides - it
// already handles missing intermediate tables and already invalidates
// unconditionally.
static bool clone_cow_pass(uint64_t parent_pml4_phys, uint64_t child_pml4_phys);

// Every parent page goes read-only here while the parent's other threads
// may be running on other CPUs - one TLB sync for the whole pass.
bool clone_address_space_cow(uint64_t parent_pml4_phys, uint64_t child_pml4_phys) {
    smp_tlb_batch_begin();
    bool ok = clone_cow_pass(parent_pml4_phys, child_pml4_phys);
    smp_tlb_batch_end();
    return ok;
}

static bool clone_cow_pass(uint64_t parent_pml4_phys, uint64_t child_pml4_phys) {
    uint64_t* pml4 = (uint64_t*) parent_pml4_phys;
    uint64_t* pdpt = (uint64_t*) (pml4[0] & ~((uint64_t) 0xFFF));
    uint32_t i3 = 2;
    while (i3 < 512) {
        if ((pdpt[i3] & 1) != 0) {
            uint64_t* pd = (uint64_t*) (pdpt[i3] & ~((uint64_t) 0xFFF));
            uint32_t i2 = 0;
            while (i2 < 512) {
                if ((pd[i2] & 1) != 0) {
                    uint64_t* pt = (uint64_t*) (pd[i2] & ~((uint64_t) 0xFFF));
                    uint32_t i1 = 0;
                    while (i1 < 512) {
                        if ((pt[i1] & 1) != 0) {
                            // Real bug caught during this item's own
                            // verification: stripping only the low 12
                            // bits left PAGE_NX (bit 63, set on every
                            // stack page) baked INTO paddr - cow_track()
                            // then registered a "frame" address that
                            // didn't match translate_in()'s own correctly-
                            // stripped value, so cow_is_shared() always
                            // missed, AND map_page_in() below would have
                            // written a corrupted frame-address field
                            // into the new PTE. Must strip PAGE_NX too,
                            // same as translate_in() already does.
                            uint64_t paddr = pt[i1] & ~(((uint64_t) 0xFFF) | PAGE_NX);
                            uint64_t flags = pt[i1] & (((uint64_t) 0xFFF) | PAGE_NX);
                            uint64_t cow_flags = flags & ~((uint64_t) 0x02);  // strip writable
                            uint64_t vaddr = ((uint64_t) i3 << 30) | ((uint64_t) i2 << 21) | ((uint64_t) i1 << 12);
                            if (shared_memory_owns_frame((void*) paddr)) {
                                // Shared memory stays shared: the child maps the
                                // same frame writable, no copy-on-write.
                                if (!map_page_in(child_pml4_phys, vaddr, paddr, flags)) {
                                    return false;
                                }
                                shared_memory_page_mapped((void*) paddr);
                                i1 = i1 + 1;
                                continue;
                            }
                            if (!map_page_in(parent_pml4_phys, vaddr, paddr, cow_flags)) {
                                return false;
                            }
                            if (!map_page_in(child_pml4_phys, vaddr, paddr, cow_flags)) {
                                return false;
                            }
                            if (!cow_track((void*) paddr)) {
                                return false;
                            }
                        }
                        i1 = i1 + 1;
                    }
                }
                i2 = i2 + 1;
            }
        }
        i3 = i3 + 1;
    }
    return true;
}

// Frees every private-region frame (PDPT[2]+: PT/PD/leaf data pages)
// plus the process's own PML4/PDPT frames. Never touches PDPT[0]/[1] -
// those are the shared kernel/heap sub-tables. Caller must not still be
// running on this address space (or its own kernel stack, which this
// doesn't touch).
uint32_t count_private_pages(uint64_t pml4_phys) {
    uint64_t* pml4 = (uint64_t*) pml4_phys;
    uint64_t* pdpt = (uint64_t*) (pml4[0] & ~((uint64_t) 0xFFF));
    uint32_t pages = 0;
    for (uint32_t i3 = 2; i3 < 512; i3++) {  // same range free_address_space() owns
        if ((pdpt[i3] & 1) == 0) {
            continue;
        }
        uint64_t* pd = (uint64_t*) (pdpt[i3] & ~((uint64_t) 0xFFF));
        for (uint32_t i2 = 0; i2 < 512; i2++) {
            if ((pd[i2] & 1) == 0) {
                continue;
            }
            uint64_t* pt = (uint64_t*) (pd[i2] & ~((uint64_t) 0xFFF));
            for (uint32_t i1 = 0; i1 < 512; i1++) {
                if ((pt[i1] & 1) != 0) {
                    pages++;
                }
            }
        }
    }
    return pages;
}

static void release_frame(uint64_t paddr) {
    void* frame = (void*) paddr;
    // Same order and reasoning as free_address_space(): cow_should_free()
    // always runs (it drops a COW refcount even when the answer is no).
    bool shared = shared_memory_page_unmapped(frame);
    if (cow_should_free(frame) && !shared) {
        free_frame(frame);
    }
}

void release_user_page(uint64_t pml4_phys, uint64_t vaddr) {
    uint64_t paddr = unmap_page_in(pml4_phys, vaddr);
    if (paddr != 0) {
        release_frame(paddr);
    }
}

// One TLB sync per RELEASE_BATCH pages instead of one per page (an IPI and
// a wait for every other CPU in this address space - most of the time a
// big unmap took). The frames are freed only after the sync: until then
// another CPU may still reach them through a stale TLB entry.
#define RELEASE_BATCH 64

void release_user_pages(uint64_t pml4_phys, uint64_t base, uint32_t pages) {
    uint64_t frames[RELEASE_BATCH];
    uint32_t p = 0;
    while (p < pages) {
        uint32_t n = 0;
        // Interrupts off: the batch depth is global, and a task switch in
        // the middle would hold back every other path's syncs.
        uint64_t flags;
        __asm__ volatile("pushfq\n\tpop %0\n\tcli" : "=r"(flags) : : "memory");
        smp_tlb_batch_begin();
        uint32_t end = pages - p < RELEASE_BATCH ? pages : p + RELEASE_BATCH;
        while (p < end) {
            uint64_t paddr = unmap_page_in(pml4_phys, base + (uint64_t) p * 4096);
            if (paddr != 0) {
                frames[n++] = paddr;
            }
            p = p + 1;
        }
        smp_tlb_batch_end();
        __asm__ volatile("push %0\n\tpopfq" : : "r"(flags) : "memory", "cc");
        for (uint32_t i = 0; i < n; i++) {
            release_frame(frames[i]);
        }
    }
}

// Frees every page table below pdpt[i3..511] and every leaf frame no one
// else still owns. The PDPT page itself stays - the caller frees it.
static void free_pdpt_from(uint64_t* pdpt, uint32_t i3) {
    while (i3 < 512) {
        if ((pdpt[i3] & 1) != 0) {
            uint64_t* pd = (uint64_t*) (pdpt[i3] & ~((uint64_t) 0xFFF));
            uint32_t i2 = 0;
            while (i2 < 512) {
                if ((pd[i2] & 1) != 0) {
                    uint64_t* pt = (uint64_t*) (pd[i2] & ~((uint64_t) 0xFFF));
                    uint32_t i1 = 0;
                    while (i1 < 512) {
                        if ((pt[i1] & 1) != 0) {
                            // Real bug found with SMP testing (2026-12-06): this
                            // used to keep PAGE_NX (bit 63) in the address. Every
                            // NX page (stacks, thread stacks) then missed its COW
                            // entry, so cow_should_free() called it private and a
                            // frame the parent still mapped went back to the
                            // allocator - a fork()ed parent and a later process
                            // ended up sharing memory.
                            void* leaf_frame = (void*) (pt[i1] & ~(((uint64_t) 0xFFF) | PAGE_NX));
                            // Real bug found 2026-09-08 (Faza I point 8) -
                            // see shared_memory_owns_frame()'s own comment.
                            // Only leaf DATA pages need this check - the
                            // PT/PD/PDPT/PML4 structure pages below are
                            // never shared between processes even when
                            // some of the data they point to is.
                            // cow_should_free() always runs first (it has a
                            // real side effect - decrementing a tracked
                            // frame's refcount - even when the answer ends
                            // up being "no, don't free" because
                            // shared_memory_owns_frame() also says no).
                            bool shared = shared_memory_page_unmapped(leaf_frame);
                            if (cow_should_free(leaf_frame) && !shared) {
                                free_frame(leaf_frame);
                            }
                        }
                        i1 = i1 + 1;
                    }
                    free_frame((void*) (pd[i2] & ~((uint64_t) 0xFFF)));
                }
                i2 = i2 + 1;
            }
            free_frame((void*) (pdpt[i3] & ~((uint64_t) 0xFFF)));
        }
        i3 = i3 + 1;
    }
}

void free_address_space(uint64_t pml4_phys) {
    uint64_t* pml4 = (uint64_t*) pml4_phys;
    // PML4[0]'s PDPT[0..1] are the shared identity map and kernel heap:
    // only the process's own region from PDPT[2] up is freed there. Every
    // other lower-half entry is the process's alone (the kernel maps
    // nothing above 2GB) - normally empty, but a stand-in page for a bad
    // syscall buffer can land at any user address (kernel/isr/isr.c's
    // stand_in_user_page()), and its tables must not leak.
    for (uint32_t i4 = 0; i4 < 256; i4++) {
        if ((pml4[i4] & 1) != 0) {
            uint64_t* pdpt = (uint64_t*) (pml4[i4] & ~((uint64_t) 0xFFF));
            free_pdpt_from(pdpt, i4 == 0 ? 2 : 0);
            free_frame(pdpt);
        }
    }
    free_frame((void*) pml4_phys);
}

void load_cr3(uint64_t phys) {
    __asm__ volatile("mov %0, %%cr3" : : "r"(phys) : "memory");
}

// TSS.RSP0 is an absolute reset point the CPU loads on every ring3->ring0
// transition - must be switched per-task, or a concurrent transition corrupts it.
#pragma GCC visibility push(hidden)
extern uint8_t tss_start;
#pragma GCC visibility pop

void set_tss_rsp0(uint64_t rsp0) {
    uint32_t* low = (uint32_t*) ((uint64_t) &tss_start + 4);
    uint32_t* high = (uint32_t*) ((uint64_t) &tss_start + 8);
    *low = (uint32_t) (rsp0 & 0xFFFFFFFF);
    *high = (uint32_t) (rsp0 >> 32);
}
