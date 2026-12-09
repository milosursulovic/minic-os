#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

// User stacks that grow on demand, with a guard page below each.
//
// They live in their own part of the private address space, PDPT[3]
// (0xC0000000-0xFFFFFFFF): above the loaded image (0x80000000 + ASLR) and
// the Memory.map regions (0xA0000000-0xBFFFFFFF), so neither a big image
// nor a big stack can run into the other.
//
//   0xFF800000 - 0xFFFFFFFF   main thread: 8MB reserve
//   below it, 1MB per slot    threads: USTACK_THREAD_SLOTS slots
//
// Only a reserve's top page is mapped up front; the page fault handler
// maps each further page (zeroed, writable, NX) the first time it is
// touched, by the program or by the kernel on its behalf (syscalls write
// straight into user buffers). The lowest page of every reserve is the
// guard: never mapped, so running off the end of a stack faults there
// and kills the process instead of silently writing into whatever lies
// below.
//
// A process spawned with an explicit stack address (the ring3 demos and
// syscall 6 keep theirs - tests depend on exactly where it is) keeps that
// fixed stack for its main thread; its threads still get slots here.

#define USTACK_MAIN_RESERVE (8ULL * 1024 * 1024)
#define USTACK_MAIN_TOP 0x100000000ULL
#define USTACK_MAIN_LOW (USTACK_MAIN_TOP - USTACK_MAIN_RESERVE)
#define USTACK_THREAD_RESERVE (1ULL * 1024 * 1024)
#define USTACK_THREAD_SLOTS 64

// Address of the main thread's top stack page (what spawn's stack_vaddr
// means), for a process whose main stack lives here.
#define USTACK_MAIN_TOP_PAGE (USTACK_MAIN_TOP - 4096)

// Maps the zeroed top page of a reserve whose top page starts at
// top_page. False if out of frames (nothing left mapped).
bool ustack_map_top(uint64_t cr3, uint64_t top_page);

// A free thread slot of process_index, marked used; -1 if all are taken.
int ustack_thread_slot_alloc(int process_index);
void ustack_thread_slot_free(int process_index, int slot);
// The top page of thread slot `slot`.
uint64_t ustack_thread_top_page(int slot);

#define USTACK_FAULT_NONE 0    // not a stack address: the caller's usual handling
#define USTACK_FAULT_MAPPED 1  // a reserve page, now mapped: retry the access
#define USTACK_FAULT_GUARD 2   // a guard page: stack overflow

// For a not-present page fault at `addr` in the current address space
// `cr3`, belonging to process_index.
int ustack_fault(int process_index, uint64_t cr3, uint64_t addr);

#pragma GCC visibility pop
