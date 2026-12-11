#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

// Memory.map (Faza I point 4): anonymous, page-granular memory regions a
// process asks the kernel for at runtime, with real per-region protection.
// The kernel picks the address (first fit inside [MEM_MAP_BASE,
// MEM_MAP_END) - the rest of the private region below it belongs to the
// loaded image, its stacks and ASLR'd builtins). Pages are allocated and
// zeroed up front, never lazily. A region is always mapped/unmapped/
// reprotected as a whole - no partial operations.

#define MEM_PROT_READ 1
#define MEM_PROT_WRITE 2
#define MEM_PROT_EXEC 4

#define MEM_MAX_REGIONS 256  // the browser alone keeps ~30 (one per growable parser buffer)
#define MEM_MAP_MAX_PAGES 16384  // 64MB per region (a decoded photo)
#define MEM_MAP_BASE 0xA0000000ULL
#define MEM_MAP_END 0xC0000000ULL

typedef struct {
    bool used;
    uint64_t base;
    uint32_t pages;
    uint8_t prot;  // MEM_PROT_* bits
} mem_region;

// Region table lifecycle, called from spawn_process() / fork().
void mem_regions_reset(int process_index);
void mem_regions_copy(int child_process, int parent_process);

// Returns the region's base address, or 0 on failure (bad length/prot,
// no free slot or address range, out of frames - nothing is left mapped).
uint64_t mem_map(int process_index, uint64_t length, uint64_t prot);
// base/length must name exactly one whole existing region.
bool mem_unmap(int process_index, uint64_t base, uint64_t length);
bool mem_protect(int process_index, uint64_t base, uint64_t length, uint64_t prot);

// For the copy-on-write write-fault path: the PTE flags a private copy of
// the page at vaddr must get. Outside any region: user + writable, keeping
// the shared page's own NX bit (old_pte_flags) - a stack page stays
// non-executable in both parent and child - and *write_allowed is true.
// Inside a region it follows the region's own protection, and
// *write_allowed is false for a region without MEM_PROT_WRITE (that write
// must fault, not be "repaired").
uint64_t mem_cow_flags(int process_index, uint64_t vaddr, uint64_t old_pte_flags, bool* write_allowed);

#pragma GCC visibility pop
