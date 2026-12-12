#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

// PTE bit 63; meaningful because boot.s enables EFER.NXE at boot.
#define PAGE_NX 0x8000000000000000ULL

// A process's own part of the address space - everything the kernel
// itself maps (identity map, heap, MMIO windows) lives below it.
#define USER_SPACE_LOW 0x80000000ULL
#define USER_SPACE_HIGH 0x0000800000000000ULL

// Page-aligned [vaddr, vaddr + bytes) lies wholly in user space - required
// before mapping anything at an address a process chose: below
// USER_SPACE_LOW the page tables are the kernel's own, shared by every
// address space (2MB identity pages a 4KB mapping would corrupt).
static inline bool user_pages_ok(uint64_t vaddr, uint64_t bytes) {
    return (vaddr & 0xFFF) == 0 && vaddr >= USER_SPACE_LOW && vaddr < USER_SPACE_HIGH
        && bytes <= USER_SPACE_HIGH - vaddr;
}

extern uint64_t g_pml4_phys;

void read_pml4(void);
bool map_page_in(uint64_t pml4_phys, uint64_t vaddr, uint64_t paddr, uint64_t flags);
bool map_page(uint64_t vaddr, uint64_t paddr, uint64_t flags);
uint64_t translate_in(uint64_t pml4_phys, uint64_t vaddr);
uint64_t unmap_page_in(uint64_t pml4_phys, uint64_t vaddr);
// The leaf PTE's flag bits (low 12 + PAGE_NX) for vaddr, or 0 if unmapped.
uint64_t pte_flags_in(uint64_t pml4_phys, uint64_t vaddr);
uint64_t clone_address_space(void);
// Real copy-on-write fork() (Faza I point 4, item 8) - walks parent's
// own private region (PDPT[2]+, same shape free_address_space()'s own
// walk already uses) and, for every present leaf, demotes the PARENT's
// own mapping to read-only AND maps the exact same frame read-only into
// child_pml4_phys at the same vaddr, registering it with
// kernel/mm/cow/cow.h's cow_track(). child_pml4_phys must already be a
// fresh clone_address_space() result (shared kernel/heap sub-tables,
// empty private region). Returns false only on a real allocation
// failure partway through (out of frames for a new intermediate table).
bool clone_address_space_cow(uint64_t parent_pml4_phys, uint64_t child_pml4_phys);
// Unmaps one user page and frees its frame unless something else still
// owns it (a COW relative, a shared-memory region).
void release_user_page(uint64_t pml4_phys, uint64_t vaddr);
// The same for `pages` consecutive pages from base, with one TLB sync per
// batch of them.
void release_user_pages(uint64_t pml4_phys, uint64_t base, uint32_t pages);
void free_address_space(uint64_t pml4_phys);
// Present 4KB pages in a process's own part of its address space (2GB
// and up - below that is the shared identity map). COW-shared pages
// count for every process mapping them.
uint32_t count_private_pages(uint64_t pml4_phys);
void load_cr3(uint64_t phys);
void set_tss_rsp0(uint64_t rsp0);

#pragma GCC visibility pop
