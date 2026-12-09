#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "../mm/paging/paging.h"

#pragma GCC visibility push(hidden)

// A pointer a process handed a syscall (an argument, or a field of an
// argument struct) must point into user space before the kernel reads or
// writes through it: below USER_SPACE_LOW is the kernel's own identity map
// and heap, writable for the kernel - a pointer there would let a process
// read or overwrite kernel memory. Checking the start is enough: a buffer
// runs upward and everything from USER_SPACE_LOW up is user space. What is
// mapped there is not checked - an unmapped or read-only page faults and
// the process is killed once the syscall ends (kernel/isr/isr.c's
// stand_in_user_page()).
static inline bool user_ptr(uint64_t addr) {
    return addr >= USER_SPACE_LOW && addr < USER_SPACE_HIGH;
}

// The same for a buffer of len bytes: an empty one is never touched, so
// any address (NULL included) is fine for it.
static inline bool user_buf(uint64_t addr, uint64_t len) {
    return len == 0 || user_ptr(addr);
}

#pragma GCC visibility pop
