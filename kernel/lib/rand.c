#include "rand.h"
#include "../security/random/random.h"

uint32_t rand_next(void) {
    uint32_t v;
    random_bytes(&v, sizeof(v));
    return v;
}

uint64_t randomize_load_vaddr(uint64_t base) {
    return base + ((uint64_t) (rand_next() % ASLR_SLOTS) * 4096);
}
