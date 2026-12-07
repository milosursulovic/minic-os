#pragma once
#include "core.h"

// Memory.map (Faza I point 4) - wraps syscalls 111-113. Anonymous,
// zero-filled, page-granular regions in the caller's own address space;
// the kernel picks the address. GT_MEM_READ is mandatory in every prot.
// A region is always unmapped/reprotected as a whole: pass the exact
// base and length gt_mem_map() was called with.

#define GT_MEM_READ 1
#define GT_MEM_WRITE 2
#define GT_MEM_EXEC 4

// Returns the region's base address, or 0 on failure. length: 1 byte to 64MB
// (rounded up to whole pages).
static __attribute__((unused)) uint64_t gt_mem_map(uint64_t length, uint64_t prot) {
    uint64_t base = gt_syscall(111, length, prot, 0);
    return base == (uint64_t) -1 ? 0 : base;
}

static __attribute__((unused)) bool gt_mem_unmap(uint64_t base, uint64_t length) {
    return gt_syscall(112, base, length, 0) == 0;
}

static __attribute__((unused)) bool gt_mem_protect(uint64_t base, uint64_t length, uint64_t prot) {
    return gt_syscall(113, base, length, prot) == 0;
}
