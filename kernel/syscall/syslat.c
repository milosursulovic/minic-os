// Per-syscall stretch timing (syslat.h).

#include "syslat.h"
#include "../lib/strings.h"
#include "../drivers/io/io.h"
#include "../isr/isr.h"

typedef struct {
    uint64_t max_cycles;
    uint64_t stretches;
    uint64_t over_1ms;
    uint64_t over_1ms_resumed;  // of those, began in yield()
} syslat_entry;

static syslat_entry g_syslat[SYSLAT_SYSCALLS];
static uint64_t g_cycles_per_ms;  // measured at the first report

static uint64_t rdtsc(void) {
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t) hi << 32) | lo;
}

static void record(task* t) {
    uint64_t cycles = rdtsc() - t->syscall_stretch_start;
    syslat_entry* e = &g_syslat[t->syscall_num % SYSLAT_SYSCALLS];
    e->stretches++;
    if (cycles > e->max_cycles) {
        e->max_cycles = cycles;
    }
    if (g_cycles_per_ms && cycles > g_cycles_per_ms) {
        e->over_1ms++;
        if (t->syscall_resumed) {
            e->over_1ms_resumed++;
        }
    }
}

void syslat_enter(task* t, uint64_t num) {
    t->syscall_num = (uint32_t) num;
    t->in_syscall = true;
    t->syscall_resumed = false;
    t->syscall_stretch_start = rdtsc();
}

void syslat_leave(task* t) {
    if (t->in_syscall) {
        record(t);
        t->in_syscall = false;
    }
}

void syslat_switch_out(task* t) {
    if (t->in_syscall) {
        record(t);
    }
}

void syslat_switch_in(task* t) {
    if (t->in_syscall) {
        t->syscall_resumed = true;
        t->syscall_stretch_start = rdtsc();
    }
}

// TSC cycles per millisecond against the 100 Hz timer: 10 ticks from one
// tick edge to another. Called from the shell, interrupts on.
static void calibrate(void) {
    if (g_cycles_per_ms) {
        return;
    }
    uint64_t t = g_tick_count;
    while (g_tick_count == t) {
        __asm__ volatile("pause");
    }
    uint64_t start = rdtsc();
    t = g_tick_count;
    while (g_tick_count < t + 10) {
        __asm__ volatile("pause");
    }
    g_cycles_per_ms = (rdtsc() - start) / 100;
}

void syslat_reset(void) {
    for (int i = 0; i < SYSLAT_SYSCALLS; i++) {
        g_syslat[i].max_cycles = 0;
        g_syslat[i].stretches = 0;
        g_syslat[i].over_1ms = 0;
        g_syslat[i].over_1ms_resumed = 0;
    }
    calibrate();
}

static void field(const char* label, uint64_t value) {
    vga_print(label);
    serial_print(label);
    print_decimal(value);
}

void syslat_report(void) {
    calibrate();
    bool shown[SYSLAT_SYSCALLS] = {false};
    field("syslat: cycles per ms=", g_cycles_per_ms);
    vga_print("\n");
    serial_print("\n");
    for (int rank = 0; rank < 10; rank++) {
        int best = -1;
        for (int i = 0; i < SYSLAT_SYSCALLS; i++) {
            if (!shown[i] && g_syslat[i].stretches
                && (best < 0 || g_syslat[i].max_cycles > g_syslat[best].max_cycles)) {
                best = i;
            }
        }
        if (best < 0) {
            break;
        }
        shown[best] = true;
        syslat_entry* e = &g_syslat[best];
        field("syslat: syscall ", (uint64_t) best);
        field(" longest_us=", e->max_cycles * 1000 / g_cycles_per_ms);
        field(" stretches=", e->stretches);
        field(" over_1ms=", e->over_1ms);
        field(" resumed=", e->over_1ms_resumed);
        vga_print("\n");
        serial_print("\n");
    }
}
