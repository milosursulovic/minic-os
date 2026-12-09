// The four memory primitives gcc is allowed to call on its own, even in
// -ffreestanding mode: a struct copy or a big zero-initialisation can
// become a call to memcpy/memset, and at -O2 the loop-distribution pass
// turns hand-written copy/fill loops into them too. Every optimised
// ring3 program (GUI apps and packages - see the Makefile's USER_OBJ
// rule) links this one object, so those calls always resolve.
//
// This file itself is compiled with -fno-tree-loop-distribute-patterns:
// without it gcc would recognise memmove()'s backward byte loop as "a
// memmove" and compile it into a call to memmove - itself.

#include <stddef.h>
#include <stdint.h>

void* memcpy(void* dst, const void* src, size_t n) {
    void* ret = dst;
    __asm__ volatile("rep movsb" : "+D"(dst), "+S"(src), "+c"(n) : : "memory");
    return ret;
}

void* memset(void* dst, int value, size_t n) {
    void* ret = dst;
    __asm__ volatile("rep stosb" : "+D"(dst), "+c"(n) : "a"(value) : "memory");
    return ret;
}

void* memmove(void* dst, const void* src, size_t n) {
    uint8_t* d = (uint8_t*) dst;
    const uint8_t* s = (const uint8_t*) src;
    if (d <= s || d >= s + n) {
        return memcpy(dst, src, n);
    }
    // Overlapping with dst above src: copy from the top down so every
    // source byte is read before it is overwritten.
    while (n > 0) {
        n--;
        d[n] = s[n];
    }
    return dst;
}

int memcmp(const void* a, const void* b, size_t n) {
    const uint8_t* x = (const uint8_t*) a;
    const uint8_t* y = (const uint8_t*) b;
    for (size_t i = 0; i < n; i++) {
        if (x[i] != y[i]) {
            return x[i] < y[i] ? -1 : 1;
        }
    }
    return 0;
}
