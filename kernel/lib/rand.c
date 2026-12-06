#include "rand.h"
#include "../isr/isr.h"
#include "../drivers/rtc/rtc.h"

static uint32_t g_rand_state;
static bool g_rand_initialized;

uint32_t rand_next(void) {
    if (!g_rand_initialized) {
        uint8_t hour, minute, second;
        rtc_read_time(&hour, &minute, &second);
        uint32_t seed = (uint32_t) g_tick_count ^ ((uint32_t) hour << 16) ^ ((uint32_t) minute << 8) ^ (uint32_t) second;
        g_rand_state = seed != 0 ? seed : 0xA5A5A5A5;  // xorshift can't start at 0
        g_rand_initialized = true;
    }
    // xorshift32 (Marsaglia) - real, well-known constants, not "porting code".
    g_rand_state ^= g_rand_state << 13;
    g_rand_state ^= g_rand_state >> 17;
    g_rand_state ^= g_rand_state << 5;
    return g_rand_state;
}

uint64_t randomize_load_vaddr(uint64_t base) {
    return base + ((uint64_t) (rand_next() % ASLR_SLOTS) * 4096);
}
