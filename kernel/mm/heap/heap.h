#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

extern uint64_t g_heap_size;
extern uint64_t g_heap_cap;
extern void* g_last_alloc;

void heap_init(void);
bool heap_grow(uint64_t min_extra);
void* kalloc(uint64_t size);
void kfree(void* ptr);
uint64_t heap_free_bytes(void);

#pragma GCC visibility pop
