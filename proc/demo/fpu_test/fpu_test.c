// Userland x87/SSE (kernel/sched/fpu.h), checked from ring3. Spawned by
// the shell's `fputest [xm|mf|fork]`; FPU_MODE in its environment picks
// what it does:
//   (unset)  two threads at once, each summing 1/i in double (SSE) and
//            long double (x87) with its own rounding/precision settings.
//            Any register state leaking across a task switch changes the
//            sums' bits, which the shell-side test compares with the
//            same loops run on the host.
//   xm       unmask SSE divide-by-zero, divide by zero: #XM must kill
//            only this process
//   mf       the same for x87: #MF
//   fork     a fork child must start with its parent's MXCSR/FCW
// Built like the GUI apps (-O2, no -mgeneral-regs-only).

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../../gui_toolkit.h"

#define ITERATIONS 30000000u

// Round toward zero for SSE, 24-bit precision for x87: both change the
// sums, so a thread running with the other one's settings shows.
#define MXCSR_DEFAULT 0x1F80u
#define MXCSR_TOWARD_ZERO 0x7F80u
#define FCW_DEFAULT 0x037Fu
#define FCW_SINGLE 0x007Fu

typedef struct {
    uint64_t sse_bits;
    uint64_t x87_bits;
    uint32_t mxcsr_after;
    uint32_t fcw_after;
} result;

static result g_thread_result;
static volatile bool g_thread_done;

static void set_controls(uint32_t mxcsr, uint16_t fcw) {
    __asm__ volatile("ldmxcsr %0" : : "m"(mxcsr));
    __asm__ volatile("fldcw %0" : : "m"(fcw));
}

static void read_controls(uint32_t* mxcsr, uint32_t* fcw) {
    uint32_t m;
    uint16_t f;
    __asm__ volatile("stmxcsr %0" : "=m"(m));
    __asm__ volatile("fnstcw %0" : "=m"(f));
    *mxcsr = m;
    *fcw = f;
}

static uint64_t bits_of(double d) {
    uint64_t u;
    __builtin_memcpy(&u, &d, sizeof(u));
    return u;
}

// The loop the host side repeats; noinline keeps it one shared piece of
// code for both threads.
static __attribute__((noinline)) void sums(result* out) {
    double s = 0.0;
    long double l = 0.0L;
    for (uint32_t i = 1; i <= ITERATIONS; i++) {
        s += 1.0 / (double) i;
        l += 1.0L / (long double) i;
    }
    // The conversion runs before the controls are reset, under the same
    // x87 settings as the loop - the host does the same.
    double l_as_double = (double) l;
    out->sse_bits = bits_of(s);
    out->x87_bits = bits_of(l_as_double);
    read_controls(&out->mxcsr_after, &out->fcw_after);
}

static void worker(void) {
    set_controls(MXCSR_TOWARD_ZERO, FCW_SINGLE);
    sums(&g_thread_result);
    g_thread_done = true;
    gt_thread_exit();
}

static void print_result(const char* who, const result* r) {
    gt_debug_print(who, 0);
    gt_debug_print("fpu: sse sum bits=0x", r->sse_bits);
    gt_debug_print("fpu: x87 sum bits=0x", r->x87_bits);
    gt_debug_print("fpu: mxcsr after=0x", r->mxcsr_after);
    gt_debug_print("fpu: fcw after=0x", r->fcw_after);
}

__attribute__((section(".text.start")))
void _start(void) {
    char mode[16];
    if (gt_env_get("FPU_MODE", mode, sizeof(mode)) < 0) {
        mode[0] = '\0';
    }
    if (mode[0] == 'x') {
        set_controls(MXCSR_DEFAULT & ~(1u << 9), FCW_DEFAULT);  // ZM clear
        volatile double zero = 0.0;
        volatile double r = 1.0 / zero;
        gt_debug_print("fpu: BUG - survived an unmasked SSE divide by zero", bits_of(r));
        gt_syscall(12, 0, 0, 0);
    }
    if (mode[0] == 'm') {
        set_controls(MXCSR_DEFAULT, FCW_DEFAULT & ~(1u << 2));  // ZM clear
        volatile long double zero = 0.0L;
        volatile long double r = 1.0L / zero;
        __asm__ volatile("fwait");  // the pending x87 error is raised here at the latest
        gt_debug_print("fpu: BUG - survived an unmasked x87 divide by zero", (uint64_t) (r != 0));
        gt_syscall(12, 0, 0, 0);
    }
    if (mode[0] == 'f') {
        set_controls(MXCSR_TOWARD_ZERO, FCW_SINGLE);
        uint64_t child = gt_syscall(95, 0, 0, 0);
        uint32_t m;
        uint32_t f;
        read_controls(&m, &f);
        gt_debug_print(child == 0 ? "fpu: fork child mxcsr=0x" : "fpu: fork parent mxcsr=0x", m);
        gt_debug_print(child == 0 ? "fpu: fork child fcw=0x" : "fpu: fork parent fcw=0x", f);
        if (child != 0) {
            gt_sleep_ticks(20);  // let the child print first
        }
        gt_syscall(12, 0, 0, 0);
    }

    // A fresh process starts with the defaults.
    uint32_t m0;
    uint32_t f0;
    read_controls(&m0, &f0);
    gt_debug_print("fpu: initial mxcsr=0x", m0);
    gt_debug_print("fpu: initial fcw=0x", f0);

    int h = gt_thread_create((uint64_t) &worker);
    result mine;
    sums(&mine);  // defaults: round to nearest, 64-bit x87 precision
    gt_thread_join(h);
    gt_handle_close(h);
    print_result("fpu: main thread (nearest, x87 64-bit)", &mine);
    print_result("fpu: worker thread (toward zero, x87 24-bit)", &g_thread_result);
    gt_debug_print("fpu: worker done=0x", g_thread_done);
    gt_syscall(12, 0, 0, 0);
}
