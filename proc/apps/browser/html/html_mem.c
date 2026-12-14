// Growable buffers and the DOM arena (html_mem.h).

#include "html_mem.h"

static void copy(void* dst, const void* src, uint64_t n) {
    uint8_t* d = (uint8_t*) dst;
    const uint8_t* s = (const uint8_t*) src;
    for (uint64_t i = 0; i < n; i++) {
        d[i] = s[i];
    }
}

static void zero(void* dst, uint64_t n) {
    uint8_t* d = (uint8_t*) dst;
    for (uint64_t i = 0; i < n; i++) {
        d[i] = 0;
    }
}

bool hbuf_reserve(hbuf* b, uint32_t extra) {
    uint64_t need = (uint64_t) b->len + extra;
    if (need <= b->cap) {
        return true;
    }
    if (need > 0x7FFFFFFFu) {
        b->failed = true;
        return false;
    }
    uint64_t cap = b->cap ? b->cap : 4096;
    while (cap < need) {
        cap *= 2;
    }
    uint8_t* p = (uint8_t*) html_pages_alloc(cap);
    if (p == NULL) {
        b->failed = true;
        return false;
    }
    if (b->p != NULL) {
        copy(p, b->p, b->len);
        html_pages_free(b->p, b->cap);
    }
    b->p = p;
    b->cap = (uint32_t) cap;
    return true;
}

bool hbuf_push(hbuf* b, const void* data, uint32_t n) {
    if (!hbuf_reserve(b, n)) {
        return false;
    }
    copy(b->p + b->len, data, n);
    b->len += n;
    return true;
}

bool hbuf_putc(hbuf* b, uint8_t c) {
    if (b->len >= b->cap && !hbuf_reserve(b, 1)) {
        return false;
    }
    b->p[b->len++] = c;
    return true;
}

bool hbuf_put_utf8(hbuf* b, uint32_t cp) {
    if (cp > 0x10FFFF) {
        cp = 0xFFFD;
    }
    uint8_t s[4];
    uint32_t n;
    if (cp < 0x80) {
        return hbuf_putc(b, (uint8_t) cp);
    } else if (cp < 0x800) {
        s[0] = (uint8_t) (0xC0 | (cp >> 6));
        s[1] = (uint8_t) (0x80 | (cp & 0x3F));
        n = 2;
    } else if (cp < 0x10000) {
        s[0] = (uint8_t) (0xE0 | (cp >> 12));
        s[1] = (uint8_t) (0x80 | ((cp >> 6) & 0x3F));
        s[2] = (uint8_t) (0x80 | (cp & 0x3F));
        n = 3;
    } else {
        s[0] = (uint8_t) (0xF0 | (cp >> 18));
        s[1] = (uint8_t) (0x80 | ((cp >> 12) & 0x3F));
        s[2] = (uint8_t) (0x80 | ((cp >> 6) & 0x3F));
        s[3] = (uint8_t) (0x80 | (cp & 0x3F));
        n = 4;
    }
    return hbuf_push(b, s, n);
}

bool hbuf_put_u32(hbuf* b, uint32_t v) {
    return hbuf_push(b, &v, 4);
}

bool hbuf_put_ptr(hbuf* b, const void* p) {
    return hbuf_push(b, &p, sizeof(p));
}

void hbuf_free(hbuf* b) {
    if (b->p != NULL) {
        html_pages_free(b->p, b->cap);
    }
    b->p = NULL;
    b->len = 0;
    b->cap = 0;
    b->failed = false;
}

// ---- arena ----

struct arena_chunk {
    arena_chunk* next;
    uint64_t size;  // including this header
};

#define ARENA_CHUNK_MIN (256u * 1024u)
#define ARENA_HEADER ((sizeof(arena_chunk) + 15u) & ~(uint64_t) 15u)

void* arena_alloc(arena* a, uint64_t size) {
    size = (size + 7) & ~(uint64_t) 7;
    if (size == 0) {
        size = 8;
    }
    if (size > a->left) {
        // Each chunk at least half of what the arena holds: the number of
        // chunks (one mapping each in the browser, of 256 per process)
        // grows with the log of the size, at most a third left unused.
        uint64_t chunk = a->min_chunk ? a->min_chunk : ARENA_CHUNK_MIN;
        while (chunk < a->total / 2) {
            chunk *= 2;
        }
        while (chunk - ARENA_HEADER < size) {
            chunk *= 2;
        }
        arena_chunk* c = (arena_chunk*) html_pages_alloc(chunk);
        if (c == NULL) {
            return NULL;
        }
        c->next = a->chunks;
        c->size = chunk;
        a->chunks = c;
        a->cur = (uint8_t*) c + ARENA_HEADER;
        a->left = chunk - ARENA_HEADER;
        a->total += chunk;
    }
    void* p = a->cur;
    a->cur += size;
    a->left -= size;
    zero(p, size);
    a->last = p;
    a->last_size = size;
    return p;
}

void* arena_grow(arena* a, void* p, uint64_t old_size, uint64_t new_size) {
    if (p != NULL && p == a->last) {
        uint64_t want = (new_size + 7) & ~(uint64_t) 7;
        if (want <= a->last_size) {
            return p;
        }
        if (want - a->last_size <= a->left) {
            zero(a->cur, want - a->last_size);
            a->cur += want - a->last_size;
            a->left -= want - a->last_size;
            a->last_size = want;
            return p;
        }
    }
    void* q = arena_alloc(a, new_size);
    if (q != NULL && p != NULL) {
        copy(q, p, old_size);
    }
    return q;
}

void arena_free(arena* a) {
    arena_chunk* c = a->chunks;
    while (c != NULL) {
        arena_chunk* next = c->next;
        html_pages_free(c, c->size);
        c = next;
    }
    a->chunks = NULL;
    a->cur = NULL;
    a->left = 0;
    a->last = NULL;
    a->last_size = 0;
    a->total = 0;
}
