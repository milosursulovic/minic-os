#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

// Real frame-backed shared memory - two (or more) processes mapping the
// SAME physical frames into their own address spaces via
// kernel/mm/paging/paging.h's map_page_in(), the same mechanism
// clone_address_space() already relies on for per-process isolation,
// just deliberately pointed at one shared frame instead of a private
// one. Backs syscalls 55-57.
#define SHM_SLOTS 4
#define SHM_MAX_PAGES 4  // 16KB cap per region - generous for a demo

typedef struct {
    bool used;
    uint32_t page_count;
    void* frames[SHM_MAX_PAGES];
    uint32_t mappings;  // live (address space, page) mappings of its frames
} shared_region;

extern shared_region g_shared_regions[SHM_SLOTS];

// page_count = ceil(size/4096), capped at SHM_MAX_PAGES. Allocates that
// many real physical frames (kernel/mm/frames/frames.h's alloc_frame()).
// Returns a slot index, or -1 (out of slots, or size exceeds the cap).
int alloc_shared_memory(uint32_t size);
// Maps every frame into the given address space (any process's cr3, not
// just the caller's own - that's what makes mapping into a just-spawned
// child possible) at vaddr, vaddr+4096, ... - writable+user (0x06, the
// same flag value proc/process.c's spawn_process() already uses).
bool shared_memory_map(int index, uint64_t cr3, uint64_t vaddr);
// True if frame is a page of any currently-active shared region.
bool shared_memory_owns_frame(void* frame);
// A region's frames live until no address space maps any of them and no
// SharedMemory object refers to the region. These keep that count: fork
// mapping a region page into the child calls _mapped; every path dropping
// a user mapping (address-space teardown, release_user_page()) calls
// _unmapped, which frees the region when that was the last use. Both
// return true if frame is a region page - then the caller must not free
// the frame itself.
bool shared_memory_page_mapped(void* frame);
bool shared_memory_page_unmapped(void* frame);
// The SharedMemory object for region slot was just freed (its handle
// closed, or its process exited).
void shared_memory_object_freed(int slot);

#pragma GCC visibility pop
