#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

// Symmetric multiprocessing (Faza I point 1 - CPU management).
//
// The application processors listed in the ACPI MADT are started with
// INIT-SIPI-SIPI (kernel/smp/ap_trampoline.s) and join the scheduler:
// every task has an affinity mask, kernel tasks stay on CPU 0, ring3
// tasks may run on any CPU their mask allows.
//
// Kernel-side concurrency is a big kernel lock (BKL): a CPU holds it
// whenever it runs kernel code, and only then. Interrupt and syscall
// entry take it if the interrupted context didn't hold it (ring3, or an
// idle halt); the matching exit releases it. So user code runs truly in
// parallel on every CPU, and all of the existing single-CPU kernel code
// (which protects itself with cli) stays correct - only one CPU is ever
// inside it. yield() briefly lets a waiting CPU in, so long-running
// kernel tasks don't starve the others.
//
// Page-table changes that could leave stale TLB entries on another CPU
// (a present entry rewritten or cleared, a process killed while running
// elsewhere) are followed by a synchronous TLB sync: an IPI to every CPU
// currently running in that address space, which reloads CR3 (or, if
// its task was killed, switches to the kernel's own address space before
// leaving it) and acknowledges.

#define MAX_CPUS 16

typedef struct {
    bool started;   // AP reached ap_main (BSP's bring-up handshake)
    bool online;    // in the scheduler
    uint8_t apic_id;
    int current_task;
    bool holds_bkl;
    volatile bool sync_pending;
    uint64_t sync_cr3;  // which address space the pending sync is about
    int idle_task;  // APs only: the task that halts when nothing else can run
    uint64_t timer_ticks;  // LAPIC timer interrupts taken (APs)
    volatile bool halted;  // inside cpu_idle_halt()'s hlt right now
    uint64_t idle_ticks;   // timer ticks that found this CPU halted
    uint64_t isr_start;    // TSC when the interrupt being handled began, 0 = none (syslat)
    uint64_t isr_vector;
    uint32_t tss[26];      // this CPU's 104-byte TSS (APs; CPU 0 uses boot.s's)
} cpu_state;

extern cpu_state g_cpus[MAX_CPUS];
extern int g_cpu_count;  // CPUs online, BSP included
extern uint32_t g_online_cpu_mask;  // bit n = CPU n is in the scheduler

// Which CPU this code runs on: every CPU loads its own TSS selector
// (0x28 + 16 * index) into TR, so `str` answers it in one instruction -
// no per-CPU segment base that ring3 could clobber, no MMIO read.
static inline int cpu_index(void) {
    uint16_t selector;
    __asm__ volatile("str %0" : "=r"(selector));
    return (selector - 0x28) >> 4;
}

// Brings up every enabled AP in the MADT. Needs interrupts on (the LAPIC
// timer is calibrated against the PIT); returns the CPUs online.
int smp_init(void);

bool bkl_enter(void);
void bkl_exit(bool took);
// A timer tick's way in: like bkl_enter(), except that when another CPU
// holds the lock and the running task's quantum isn't used up, it doesn't
// wait - it charges the tick to the task and returns BKL_TICK_SKIPPED (the
// caller then only acknowledges the interrupt). Waiting would hold this
// CPU's interrupts off for as long as the holder runs, a disk read can
// take a second, and every tick in between would be lost.
#define BKL_TICK_HELD 0     // this CPU already held it: bkl_exit(false)
#define BKL_TICK_TOOK 1     // taken: bkl_exit(true)
#define BKL_TICK_SKIPPED 2  // not taken, tick charged
int bkl_enter_tick(void);
// If another CPU is waiting for the BKL, hand it over and wait for it
// back. Needs the lock held. yield() calls it; so must any kernel loop
// that runs long without yielding, or every other CPU's syscalls and
// interrupts wait for this CPU's next timer tick.
void bkl_yield_point(void);
// hlt without holding the BKL (the shell's and the AP idle loops).
void cpu_idle_halt(void);

// After changing a present mapping of address space `cr3`: flush it on
// every other CPU running in it. No-op with one CPU.
void smp_tlb_sync(uint64_t cr3);
// Coalesces the syncs of a bulk change (fork's copy-on-write pass) into
// one, issued at smp_tlb_batch_end().
void smp_tlb_batch_begin(void);
void smp_tlb_batch_end(void);
// Makes sure no other CPU still runs (or spins) inside a dying address
// space before its frames are freed.
void smp_evict_address_space(uint64_t cr3);

// The TLB-sync IPI's handler - runs before the BKL is taken. True if the
// interrupted task was killed meanwhile (the caller must reschedule).
bool smp_handle_sync_ipi(void);
// TSS.RSP0 of the calling CPU.
void smp_set_rsp0(uint64_t rsp0);
// The LAPIC timer tick on an AP (scheduler preemption there).
void smp_timer_tick(void);
// An AP's LAPIC timer interrupt, from interrupt_handler(). When it
// interrupted code that doesn't hold the BKL (user code, idle), it never
// waits for the lock: if the lock is busy the tick is only charged, and
// preemption happens on a later tick. Returns false if it interrupted
// kernel code (the caller then handles it the normal, locked way).
bool smp_timer_tick_entry(void);

#pragma GCC visibility pop
