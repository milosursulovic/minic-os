#pragma once
// Memory for the HTML parser and the DOM: growable buffers (the tokenizer's
// and tree builder's scratch, reused for the whole parse) and an arena
// (the DOM, freed in one go with its document).
//
// The pages underneath come from two hooks the program provides: the
// browser maps them (gt_mem_map), the host test harness mallocs them.
// Nothing here is thread safe; one parse and its document belong to one
// thread at a time.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

void* html_pages_alloc(uint64_t bytes);  // NULL when out of memory
void html_pages_free(void* p, uint64_t bytes);

// A byte buffer that grows by doubling. Every function returns false (and
// leaves the buffer as it was) when memory runs out.
typedef struct {
    uint8_t* p;
    uint32_t len;
    uint32_t cap;
    bool failed;  // sticky: some append ran out of memory (and was dropped)
} hbuf;

bool hbuf_reserve(hbuf* b, uint32_t extra);
bool hbuf_push(hbuf* b, const void* data, uint32_t n);
bool hbuf_putc(hbuf* b, uint8_t c);
// A lone surrogate (only test input has them; the UTF-8 decoder never makes
// one) is written as its 3-byte form rather than lost.
bool hbuf_put_utf8(hbuf* b, uint32_t cp);
bool hbuf_put_u32(hbuf* b, uint32_t v);    // for arrays of code points
bool hbuf_put_ptr(hbuf* b, const void* p); // for arrays of pointers
void hbuf_free(hbuf* b);

#define HBUF_U32(b) ((uint32_t*) (b)->p)
#define HBUF_U32_LEN(b) ((b)->len / 4)
#define HBUF_PTRS(b, type) ((type*) (b)->p)
#define HBUF_PTR_LEN(b) ((b)->len / sizeof(void*))

// Bump allocation in chunks that grow with the arena (log-many chunks);
// arena_free() returns every chunk.
typedef struct arena_chunk arena_chunk;
typedef struct {
    arena_chunk* chunks;
    uint8_t* cur;
    uint64_t left;
    void* last;        // the most recent allocation, which arena_grow() can extend in place
    uint64_t last_size;
    uint64_t total;    // bytes taken from the hooks
    uint64_t min_chunk;  // the first chunk's size; 0: 256KB
} arena;

void* arena_alloc(arena* a, uint64_t size);  // 8-byte aligned, zeroed; NULL when out of memory
// Makes the block p (old_size bytes) at least new_size bytes, moving it
// unless it was the last allocation and its chunk has room.
void* arena_grow(arena* a, void* p, uint64_t old_size, uint64_t new_size);
void arena_free(arena* a);

#pragma GCC visibility pop
