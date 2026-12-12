// SMP bring-up, the big kernel lock and cross-CPU TLB sync - see smp.h.

#include "smp.h"
#include "lapic.h"
#include "../drivers/acpi/acpi.h"
#include "../drivers/io/io.h"
#include "../drivers/interrupts_init/interrupts_init.h"
#include "../isr/isr.h"
#include "../mm/heap/heap.h"
#include "../mm/frames/frames.h"
#include "../mm/paging/paging.h"
#include "../sched/task.h"
#include "../syscall/syslat.h"
#include "../lib/strings.h"
#include "../audio/audio.h"

#define AP_TRAMPOLINE_BASE 0x8000
#define AP_STACK_SIZE 16384
#define TSS_SELECTOR_BASE 0x28
#define GDT_FIXED_ENTRIES 5  // null, code64, data64, code64 ring3, data64 ring3 (= boot.s)

// CPU 0 boots holding the lock: ticket 0 is taken, the next is 1.
cpu_state g_cpus[MAX_CPUS] = { [0] = { .started = true, .online = true, .holds_bkl = true, .idle_task = -1 } };
int g_cpu_count = 1;
uint32_t g_online_cpu_mask = 1;

static volatile uint32_t g_bkl_next_ticket = 1;
static volatile uint32_t g_bkl_now_serving = 0;

static uint32_t g_lapic_ticks_per_tick;
static volatile int g_ap_booting;
static volatile uint64_t g_ap_stack_top;

// The GDT the APs load: boot.s's five fixed descriptors, then one 16-byte
// TSS descriptor per CPU at selector 0x28 + 16 * cpu (CPU 0's slot stays
// unused - it keeps boot.s's own GDT and TSS). cpu_index() relies on
// exactly this selector layout.
static uint64_t g_ap_gdt[GDT_FIXED_ENTRIES + 2 * MAX_CPUS] __attribute__((aligned(16)));

typedef struct __attribute__((packed)) {
    uint16_t limit;
    uint64_t base;
} descriptor_pointer;

static descriptor_pointer g_ap_gdt_pointer;

#pragma GCC visibility push(hidden)
extern uint8_t ap_trampoline_start;
extern uint8_t ap_trampoline_end;
extern uint8_t ap_param_cr3;
extern uint8_t ap_param_stack;
extern uint8_t ap_param_entry;
#pragma GCC visibility pop

static uint64_t disable_interrupts(void) {
    uint64_t saved_flags;
    __asm__ volatile("pushfq\n\tpop %0\n\tcli" : "=r"(saved_flags) : : "memory");
    return saved_flags;
}

static void restore_interrupts(uint64_t saved_flags) {
    __asm__ volatile("push %0\n\tpopfq" : : "r"(saved_flags) : "memory", "cc");
}

static void cpu_relax(void) {
    __asm__ volatile("pause" : : : "memory");
}

static uint64_t read_cr3(void) {
    uint64_t value;
    __asm__ volatile("mov %%cr3, %0" : "=r"(value));
    return value;
}

// --- TLB sync ---

// Runs on the target CPU (IPI handler, or while it spins for the BKL):
// flush this CPU's TLB, or - if its task was killed - get off the dying
// address space entirely. Then acknowledge.
static void do_sync(cpu_state* c) {
    int current = c->current_task;
    if (current >= 0 && !g_tasks[current].used) {
        load_cr3(g_pml4_phys);
    } else {
        load_cr3(read_cr3());  // reload = flush every non-global entry
    }
    __atomic_store_n(&c->sync_pending, false, __ATOMIC_RELEASE);
}

bool smp_handle_sync_ipi(void) {
    cpu_state* c = &g_cpus[cpu_index()];
    if (__atomic_load_n(&c->sync_pending, __ATOMIC_ACQUIRE)) {
        do_sync(c);
    }
    lapic_eoi();
    int current = c->current_task;
    return current >= 0 && !g_tasks[current].used;
}

// Caller holds the BKL, so no target can switch tasks (or address
// spaces) while this runs: whichever CPUs run in `cr3` now are the ones
// that can hold stale entries. cr3 == 0 means every other CPU.
static void send_sync(uint64_t cr3) {
    int me = cpu_index();
    bool waiting[MAX_CPUS];
    int i = 0;
    while (i < MAX_CPUS) {
        waiting[i] = false;
        cpu_state* c = &g_cpus[i];
        if (i != me && c->online) {
            int current = c->current_task;
            if (cr3 == 0 || (current >= 0 && g_tasks[current].cr3 == cr3)) {
                c->sync_cr3 = cr3;
                __atomic_store_n(&c->sync_pending, true, __ATOMIC_RELEASE);
                lapic_send_ipi(c->apic_id, LAPIC_SYNC_VECTOR);
                waiting[i] = true;
            }
        }
        i = i + 1;
    }
    i = 0;
    while (i < MAX_CPUS) {
        if (waiting[i]) {
            while (__atomic_load_n(&g_cpus[i].sync_pending, __ATOMIC_ACQUIRE)) {
                cpu_relax();
            }
        }
        i = i + 1;
    }
}

static int g_tlb_batch_depth;
static bool g_tlb_batch_dirty;

void smp_tlb_sync(uint64_t cr3) {
    if (g_cpu_count < 2) {
        return;
    }
    if (g_tlb_batch_depth > 0) {
        g_tlb_batch_dirty = true;
        return;
    }
    send_sync(cr3);
}

void smp_tlb_batch_begin(void) {
    g_tlb_batch_depth = g_tlb_batch_depth + 1;
}

void smp_tlb_batch_end(void) {
    g_tlb_batch_depth = g_tlb_batch_depth - 1;
    if (g_tlb_batch_depth == 0 && g_tlb_batch_dirty) {
        g_tlb_batch_dirty = false;
        if (g_cpu_count >= 2) {
            send_sync(0);
        }
    }
}

void smp_evict_address_space(uint64_t cr3) {
    if (g_cpu_count >= 2) {
        send_sync(cr3);
    }
}

// --- the big kernel lock (a ticket lock: FIFO, so no CPU starves) ---

static uint64_t spin_rdtsc(void) {
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t) hi << 32) | lo;
}

static void bkl_spin(cpu_state* c) {
    uint32_t ticket = __atomic_fetch_add(&g_bkl_next_ticket, 1, __ATOMIC_ACQ_REL);
    uint32_t spins = 0;
    // Waiting for the lock is the holder's stretch: an interrupt being
    // timed (syslat) doesn't count it.
    uint64_t wait_start = c->isr_start != 0 ? spin_rdtsc() : 0;
    while (__atomic_load_n(&g_bkl_now_serving, __ATOMIC_ACQUIRE) != ticket) {
        // Interrupts are off while spinning, so a TLB-sync IPI can't be
        // taken here - answer it by polling, or the CPU holding the lock
        // (waiting for our acknowledgement) would deadlock with us.
        if (__atomic_load_n(&c->sync_pending, __ATOMIC_ACQUIRE)) {
            do_sync(c);
        }
        // Nor can the timer tick that feeds the sound card, and the holder
        // may keep the lock (and its own interrupts off) for a second-long
        // disk read: feed it from here every so often (~0.1 ms).
        spins = spins + 1;
        if ((spins & 0xFFF) == 0) {
            audio_tick();
        }
        cpu_relax();
    }
    if (wait_start != 0 && c->isr_start != 0) {
        c->isr_start = c->isr_start + (spin_rdtsc() - wait_start);
    }
}

static void bkl_release(void) {
    uint32_t serving = __atomic_load_n(&g_bkl_now_serving, __ATOMIC_RELAXED);
    __atomic_store_n(&g_bkl_now_serving, serving + 1, __ATOMIC_RELEASE);
}

bool bkl_enter(void) {
    uint64_t flags = disable_interrupts();
    cpu_state* c = &g_cpus[cpu_index()];
    if (c->holds_bkl) {
        restore_interrupts(flags);
        return false;
    }
    bkl_spin(c);
    c->holds_bkl = true;
    // Killed by another CPU while this one was in ring3 (or spinning
    // right here): never return into it.
    int current = c->current_task;
    if (current >= 0 && !g_tasks[current].used) {
        yield();
    }
    restore_interrupts(flags);
    return true;
}

// Takes the lock only if it's free right now - never spins.
static bool bkl_try_enter(cpu_state* c) {
    uint32_t serving = __atomic_load_n(&g_bkl_now_serving, __ATOMIC_ACQUIRE);
    uint32_t expected = serving;
    if (!__atomic_compare_exchange_n(&g_bkl_next_ticket, &expected, serving + 1, false, __ATOMIC_ACQ_REL,
                                     __ATOMIC_RELAXED)) {
        return false;
    }
    c->holds_bkl = true;
    return true;
}

int bkl_enter_tick(void) {
    uint64_t flags = disable_interrupts();
    cpu_state* c = &g_cpus[cpu_index()];
    if (c->holds_bkl) {
        restore_interrupts(flags);
        return BKL_TICK_HELD;  // interrupted kernel code
    }
    int current = c->current_task;
    // A quantum ending only matters if yield() would hand the CPU to
    // someone else - with nothing else runnable here it just keeps the
    // current task (quantum_left stays where it is, as below), so there is
    // no reason to wait for the lock.
    bool must_switch = current >= 0 && g_tasks[current].quantum_left <= 1 && task_switch_wanted(cpu_index());
    if (!bkl_try_enter(c) && !must_switch) {
        // Lock busy, quantum not used up: charge the tick and leave -
        // this CPU's user code keeps running instead of stalling until
        // the holder is done. The tick still counts against the quantum,
        // exactly like a tick taken with the lock (scheduler_tick()):
        // otherwise every busy tick is a free extra tick, a turn lasts
        // longer than the task's priority by however many ticks happened
        // to find the lock busy, and priorities stop meaning "N ticks per
        // turn" (ring3prio's 3:1 ratio drifted past its tolerance). The
        // fields touched belong to the task running here, which nothing
        // else changes while it runs.
        if (current >= 0) {
            g_tasks[current].ticks_run = g_tasks[current].ticks_run + 1;
            if (g_tasks[current].quantum_left > 1) {
                g_tasks[current].quantum_left = g_tasks[current].quantum_left - 1;
            }
        }
        restore_interrupts(flags);
        return BKL_TICK_SKIPPED;
    }
    if (!c->holds_bkl) {
        // The quantum ends on this tick, another task is waiting for
        // this CPU, and switching needs the lock: wait for it (one
        // critical section at most) rather than let the task run on past
        // its turn.
        bkl_spin(c);
        c->holds_bkl = true;
    }
    if (current >= 0 && !g_tasks[current].used) {
        yield();  // killed meanwhile - never back into it
    }
    restore_interrupts(flags);
    return BKL_TICK_TOOK;
}

bool smp_timer_tick_entry(void) {
    int entry = bkl_enter_tick();
    if (entry == BKL_TICK_HELD) {
        return false;  // the caller's normal path
    }
    if (entry == BKL_TICK_SKIPPED) {
        lapic_eoi();
        cpu_state* c = &g_cpus[cpu_index()];
        c->timer_ticks = c->timer_ticks + 1;
        return true;
    }
    smp_timer_tick();
    bkl_exit(true);
    return true;
}

void bkl_exit(bool took) {
    if (!took) {
        return;
    }
    uint64_t flags = disable_interrupts();
    g_cpus[cpu_index()].holds_bkl = false;
    bkl_release();
    restore_interrupts(flags);
}

void bkl_yield_point(void) {
    uint32_t next = __atomic_load_n(&g_bkl_next_ticket, __ATOMIC_ACQUIRE);
    uint32_t serving = __atomic_load_n(&g_bkl_now_serving, __ATOMIC_ACQUIRE);
    if (next - serving <= 1) {
        return;  // nobody waiting
    }
    // Interrupts off across the hand-over: an interrupt between the
    // release and our own new ticket being served would take a ticket
    // behind ours on this same CPU and spin forever.
    uint64_t flags = disable_interrupts();
    cpu_state* c = &g_cpus[cpu_index()];
    // The wait for the lock is the other CPU's stretch, timed there.
    task* self = c->current_task >= 0 ? &g_tasks[c->current_task] : NULL;
    if (self) {
        syslat_switch_out(self);
    }
    c->holds_bkl = false;
    bkl_release();
    bkl_spin(c);
    c->holds_bkl = true;
    if (self) {
        syslat_switch_in(self);
    }
    restore_interrupts(flags);
}

void cpu_idle_halt(void) {
    __asm__ volatile("cli");
    cpu_state* c = &g_cpus[cpu_index()];
    bool held = c->holds_bkl;
    if (held) {
        c->holds_bkl = false;
        bkl_release();
    }
    // The timer tick that wakes the hlt sees halted set and counts an
    // idle tick (per-CPU load = 1 - idle_ticks / ticks) - interrupt_handler()
    // clears it on every wake-up.
    c->halted = true;
    __asm__ volatile("sti\n\thlt\n\tcli" : : : "memory");  // sti's one-instruction shadow covers hlt
    c->halted = false;
    if (held) {
        bkl_spin(c);
        c->holds_bkl = true;
    }
    __asm__ volatile("sti");
}

void smp_set_rsp0(uint64_t rsp0) {
    int cpu = cpu_index();
    if (cpu == 0) {
        set_tss_rsp0(rsp0);
        return;
    }
    g_cpus[cpu].tss[1] = (uint32_t) rsp0;          // RSP0 at byte offset 4
    g_cpus[cpu].tss[2] = (uint32_t) (rsp0 >> 32);
}

void smp_timer_tick(void) {
    lapic_eoi();
    cpu_state* c = &g_cpus[cpu_index()];
    c->timer_ticks = c->timer_ticks + 1;
    scheduler_tick();
}

// --- bring-up ---

static void build_ap_gdt(void) {
    g_ap_gdt[0] = 0;
    g_ap_gdt[1] = 0x00AF9A000000FFFFULL;  // code64 ring0
    g_ap_gdt[2] = 0x00AF92000000FFFFULL;  // data64 ring0
    g_ap_gdt[3] = 0x00AFFA000000FFFFULL;  // code64 ring3
    g_ap_gdt[4] = 0x00AFF2000000FFFFULL;  // data64 ring3
    int cpu = 1;
    while (cpu < MAX_CPUS) {
        uint64_t base = (uint64_t) &g_cpus[cpu].tss[0];
        uint64_t limit = sizeof(g_cpus[cpu].tss) - 1;
        g_cpus[cpu].tss[25] = (uint32_t) sizeof(g_cpus[cpu].tss) << 16;  // I/O map base past the end: no bitmap
        int slot = GDT_FIXED_ENTRIES + 2 * cpu;
        g_ap_gdt[slot] = (limit & 0xFFFF) | ((base & 0xFFFFFF) << 16) | (0x89ULL << 40)
            | (((limit >> 16) & 0xF) << 48) | (((base >> 24) & 0xFF) << 56);
        g_ap_gdt[slot + 1] = base >> 32;
        cpu = cpu + 1;
    }
    g_ap_gdt_pointer.limit = (uint16_t) (sizeof(g_ap_gdt) - 1);
    g_ap_gdt_pointer.base = (uint64_t) &g_ap_gdt[0];
}

static void ap_main(void) {
    int cpu = g_ap_booting;
    __asm__ volatile("lgdt %0" : : "m"(g_ap_gdt_pointer));
    __asm__ volatile("mov $0x10, %%ax\n\tmov %%ax, %%ds\n\tmov %%ax, %%es\n\tmov %%ax, %%ss\n\t"
                     "mov %%ax, %%fs\n\tmov %%ax, %%gs" : : : "rax", "memory");
    uint16_t tss_selector = (uint16_t) (TSS_SELECTOR_BASE + 16 * cpu);
    __asm__ volatile("ltr %0" : : "r"(tss_selector));
    idt_load();
    lapic_enable();
    fpu_cpu_init();
    uint64_t stack_top = g_ap_stack_top;
    smp_set_rsp0(stack_top);
    __atomic_store_n(&g_cpus[cpu].started, true, __ATOMIC_RELEASE);

    bkl_spin(&g_cpus[cpu]);  // interrupts are still off from the trampoline
    g_cpus[cpu].holds_bkl = true;
    int idle = task_adopt_current(cpu, stack_top);
    g_cpus[cpu].current_task = idle;
    g_cpus[cpu].idle_task = idle;
    lapic_timer_periodic(g_lapic_ticks_per_tick);
    g_online_cpu_mask = g_online_cpu_mask | (1u << cpu);
    g_cpu_count = g_cpu_count + 1;
    __atomic_store_n(&g_cpus[cpu].online, true, __ATOMIC_RELEASE);
    for (;;) {
        yield();
        cpu_idle_halt();
    }
}

static void wait_ticks(uint64_t ticks) {
    uint64_t start = g_tick_count;
    while (g_tick_count - start < ticks) {
        cpu_relax();
    }
}

// The LAPIC timer's rate isn't architectural - measure it against the
// PIT (whose 100Hz tick g_tick_count counts), so an AP's timer
// interrupt lands at the same rate as CPU 0's.
static void calibrate_lapic_timer(void) {
    wait_ticks(1);  // start on a tick edge
    lapic_timer_start_calibration();
    wait_ticks(10);
    uint32_t elapsed = lapic_timer_elapsed();
    lapic_timer_stop();
    g_lapic_ticks_per_tick = elapsed / 10;
    if (g_lapic_ticks_per_tick == 0) {
        g_lapic_ticks_per_tick = 1;
    }
}

// The trampoline page must not hold anything the kernel still reads -
// the multiboot information block is the one candidate down there.
static bool trampoline_page_free(void) {
    uint64_t mbi = g_multiboot_info_ptr;
    uint64_t mbi_len = g_multiboot_magic == MULTIBOOT2_BOOTLOADER_MAGIC && mbi != 0 ? *(uint32_t*) mbi : 120;
    return mbi == 0 || mbi + mbi_len <= AP_TRAMPOLINE_BASE || mbi >= AP_TRAMPOLINE_BASE + 0x1000;
}

static bool start_ap(int cpu, uint8_t apic_id) {
    uint8_t* stack = (uint8_t*) kalloc(AP_STACK_SIZE);
    if (stack == NULL) {
        return false;
    }
    uint8_t* page = (uint8_t*) AP_TRAMPOLINE_BASE;
    uint64_t base = (uint64_t) &ap_trampoline_start;
    *(uint64_t*) (page + ((uint64_t) &ap_param_cr3 - base)) = g_pml4_phys;
    // A function's entry expects rsp + 8 to be 16-byte aligned (as if
    // called) - the trampoline jumps, it doesn't call.
    g_ap_stack_top = ((uint64_t) stack + AP_STACK_SIZE) & ~(uint64_t) 15;
    *(uint64_t*) (page + ((uint64_t) &ap_param_stack - base)) = g_ap_stack_top - 8;
    *(uint64_t*) (page + ((uint64_t) &ap_param_entry - base)) = (uint64_t) &ap_main;
    g_cpus[cpu].apic_id = apic_id;
    g_cpus[cpu].current_task = -1;
    g_cpus[cpu].idle_task = -1;
    g_ap_booting = cpu;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);

    // INIT, then STARTUP twice (the MP spec's sequence; the second is
    // ignored by a CPU the first already started).
    lapic_send_init(apic_id);
    wait_ticks(2);
    lapic_send_startup(apic_id, (uint8_t) (AP_TRAMPOLINE_BASE >> 12));
    wait_ticks(1);
    if (!__atomic_load_n(&g_cpus[cpu].started, __ATOMIC_ACQUIRE)) {
        lapic_send_startup(apic_id, (uint8_t) (AP_TRAMPOLINE_BASE >> 12));
    }
    uint64_t start = g_tick_count;
    while (!__atomic_load_n(&g_cpus[cpu].started, __ATOMIC_ACQUIRE) && g_tick_count - start < 100) {
        cpu_relax();
    }
    if (!__atomic_load_n(&g_cpus[cpu].started, __ATOMIC_ACQUIRE)) {
        kfree(stack);
        return false;
    }
    // It now spins for the BKL we hold - hand it over until it's online.
    while (!__atomic_load_n(&g_cpus[cpu].online, __ATOMIC_ACQUIRE)) {
        bkl_yield_point();
        cpu_relax();
    }
    return true;
}

int smp_init(void) {
    if (!g_acpi.present || !g_acpi.have_madt || g_acpi.cpu_count < 2 || g_acpi.lapic_address == 0) {
        return g_cpu_count;
    }
    if (!lapic_map(g_acpi.lapic_address) || !trampoline_page_free()) {
        return g_cpu_count;
    }
    lapic_enable();
    g_cpus[0].apic_id = lapic_id();
    calibrate_lapic_timer();
    build_ap_gdt();
    uint8_t* page = (uint8_t*) AP_TRAMPOLINE_BASE;
    uint32_t len = (uint32_t) (&ap_trampoline_end - &ap_trampoline_start);
    uint32_t i = 0;
    while (i < len) {
        page[i] = (&ap_trampoline_start)[i];
        i = i + 1;
    }
    int next_cpu = 1;
    int a = 0;
    while (a < g_acpi.cpu_count && next_cpu < MAX_CPUS) {
        acpi_cpu* entry = &g_acpi.cpus[a];
        if (entry->enabled && entry->apic_id != g_cpus[0].apic_id) {
            if (start_ap(next_cpu, entry->apic_id)) {
                next_cpu = next_cpu + 1;
            } else {
                serial_print("smp: an AP failed to start\n");
            }
        }
        a = a + 1;
    }
    return g_cpu_count;
}
