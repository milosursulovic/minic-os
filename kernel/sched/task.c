// Fixed task table, round-robin scheduled, cooperative + preemptive
// (timer ISR also calls yield()). Task 0 is whatever called
// scheduler_init(), never created via create_task(). Named sleep_ticks,
// not sleep, to avoid colliding with a POSIX libc name.

#include "task.h"
#include "../mm/heap/heap.h"
#include "../mm/frames/frames.h"
#include "../mm/paging/paging.h"
#include "../isr/isr.h"
#include "../syscall/syslat.h"
#include "../../proc/ipc/channel/channel.h"
#include "../../proc/ipc/io_request/io_request.h"
#include "../../proc/ipc/net_request/net_request.h"
#include "../../proc/ipc/net_tcp_request/net_tcp_request.h"
#include "../../proc/ipc/wifi_request/wifi_request.h"
#include "../../proc/ipc/event/event.h"
#include "../../proc/ipc/mutex/mutex.h"
#include "../../proc/ipc/timer/timer.h"

#pragma GCC visibility push(hidden)
extern void switch_context(uint64_t* old_rsp_out, uint64_t new_rsp);
#pragma GCC visibility pop

// Save/restore IF - same established pattern kernel/mm/frames/frames.c's
// alloc_frame()/kernel/mm/heap/heap.c's kalloc() use (see their own
// comments for the real bug this guards against). mutex_lock()'s own
// test-and-set needs the identical protection.
static uint64_t disable_interrupts(void) {
    uint64_t saved_flags;
    __asm__ volatile("pushfq\n\tpop %0\n\tcli" : "=r"(saved_flags) : : "memory");
    return saved_flags;
}

static void restore_interrupts(uint64_t saved_flags) {
    __asm__ volatile("push %0\n\tpopfq" : : "r"(saved_flags) : "memory", "cc");
}

task g_tasks[MAX_TASKS];
int g_task_count;

void scheduler_init(void) {
    g_tasks[0].used = true;
    g_tasks[0].cr3 = g_pml4_phys;  // the shell/main loop keeps using the boot-time kernel space
    // A plain kernel task, like every create_task() one. Left at the
    // zero-initialized default it looked like g_processes[0]'s - and
    // process_terminate(0) (ring3prog faulting) took the shell with it.
    g_tasks[0].process_index = -1;
    g_tasks[0].priority = TASK_PRIORITY_DEFAULT;
    g_tasks[0].quantum_left = TASK_PRIORITY_DEFAULT;
    g_tasks[0].affinity = 1;  // CPU 0
    g_tasks[0].on_cpu = 0;
    fpu_init_state(g_tasks[0].fpu_state);
    g_task_count = 1;
    g_current_task = 0;
}

// CPU 0's idle task: switched to only when no other task (the shell, task
// 0, included) can run there - a blocked shell then really sleeps instead
// of yield() handing CPU 0 straight back to it.
static void cpu0_idle_entry(void) {
    for (;;) {
        yield();
        cpu_idle_halt();
    }
}

int scheduler_start_idle(void) {
    int index = create_task_with_cr3(&cpu0_idle_entry, g_pml4_phys);
    if (index < 0) {
        return -1;
    }
    g_tasks[index].is_idle = true;
    g_cpus[0].idle_task = index;
    return index;
}

int task_adopt_current(int cpu, uint64_t kernel_stack_top) {
    int index = create_task_with_cr3(NULL, g_pml4_phys);
    if (index < 0) {
        return -1;
    }
    task* t = &g_tasks[index];
    t->affinity = 1u << cpu;
    t->on_cpu = cpu;
    t->is_idle = true;
    t->kernel_stack_top = kernel_stack_top;
    return index;
}

// Reuses an exited slot (and its already-allocated stack - no kalloc,
// no leak) if one exists, else appends a fresh one.
int create_task_with_cr3(void (*entry)(void), uint64_t cr3) {
    int index = -1;
    int i = 0;
    while (i < g_task_count) {
        // on_cpu >= 0: exited, but some CPU is still on its kernel stack
        // (about to switch away) - not reusable yet.
        if (!g_tasks[i].used && g_tasks[i].on_cpu < 0 && !g_tasks[i].is_idle) {
            index = i;
            break;
        }
        i = i + 1;
    }

    uint64_t stack_top;
    if (index >= 0) {
        stack_top = g_tasks[index].kernel_stack_top;
    } else {
        if (g_task_count >= MAX_TASKS) {
            return -1;
        }
        uint8_t* stack_mem = (uint8_t*) kalloc(16384);
        if (stack_mem == NULL) {
            return -1;
        }
        stack_top = ((uint64_t) stack_mem + 16384) & ~((uint64_t) 15);
        index = g_task_count;
        g_task_count = g_task_count + 1;
    }

    uint64_t* sp = (uint64_t*) stack_top;
    sp = sp - 1; *sp = (uint64_t) entry;  // fake return address for switch_context's ret
    sp = sp - 1; *sp = 0;  // rbp
    sp = sp - 1; *sp = 0;  // rbx
    sp = sp - 1; *sp = 0;  // r12
    sp = sp - 1; *sp = 0;  // r13
    sp = sp - 1; *sp = 0;  // r14
    sp = sp - 1; *sp = 0;  // r15

    task* t = &g_tasks[index];
    t->saved_rsp = (uint64_t) sp;
    t->used = true;
    t->blocked = false;
    t->wake_tick = 0;
    t->cr3 = cr3;
    t->ring3_entry_vaddr = 0;
    t->ring3_user_stack_top = 0;
    t->ustack_slot = -1;
    fpu_init_state(t->fpu_state);  // a fresh thread/process: clean x87/SSE state
    t->process_index = -1;    // -1, not 0, so it can't look like g_processes[0]
    t->waiting_on = NULL;
    t->kernel_stack_top = stack_top;  // reused as this task's TSS.RSP0 target
    t->priority = TASK_PRIORITY_DEFAULT;
    t->quantum_left = TASK_PRIORITY_DEFAULT;
    t->ticks_run = 0;  // a reused slot must not inherit the previous task's CPU time
    t->affinity = 1;   // kernel tasks: CPU 0; ring3 creators widen it
    t->on_cpu = -1;
    t->is_idle = false;
    t->fault_kill = false;
    t->in_syscall = false;  // a task that exited inside a syscall left it set
    return index;
}

bool create_task(void (*entry)(void)) {
    return create_task_with_cr3(entry, g_pml4_phys) >= 0;
}

bool create_isolated_task(void (*entry)(void)) {
    uint64_t cr3 = clone_address_space();
    if (cr3 == 0) {
        return false;
    }
    return create_task_with_cr3(entry, cr3) >= 0;
}

// Real bug fixed here (self-ptr-0x20 / stuck-respawn Part 2): everything
// from `g_current_task = next` through switch_context()'s actual stack
// flip is a critical section over shared scheduler state, exactly like
// mutex_lock()'s test-and-set above - but unlike that one, it used to run
// with interrupts enabled for a cooperative caller (every IDT entry is an
// interrupt gate, so IF is only auto-cleared for the ISR-preemption call
// path). A timer IRQ landing in that window re-entered yield() with
// g_current_task already advanced to `next` but its saved_rsp not yet
// pointing at its own stack - corrupting g_tasks[next].saved_rsp with the
// interrupted (still-live) `prev` stack pointer instead. disable_interrupts()
// here closes the window; switch_context's own `sti` (right before its
// `ret`, see switch.s) is what correctly turns interrupts back on once
// we're actually running on the resumed task's stack.
void yield(void) {
    uint64_t saved_flags = disable_interrupts();
    bkl_yield_point();  // let a CPU waiting for the kernel in first
    int me = cpu_index();
    cpu_state* cpu = &g_cpus[me];
    uint32_t my_bit = 1u << me;
    int prev = cpu->current_task;
    int next = -1;
    int i = prev;
    int scanned = 0;
    // Nothing runnable: every CPU falls back to its idle task.
    while (scanned < g_task_count) {
        i = (i + 1) % g_task_count;
        scanned = scanned + 1;
        task* candidate = &g_tasks[i];
        if (!candidate->used || candidate->is_idle || (candidate->affinity & my_bit) == 0) {
            continue;  // exited, an idle task, or not allowed on this CPU
        }
        if (candidate->on_cpu >= 0 && i != prev) {
            continue;  // running on another CPU
        }
        if (candidate->blocked) {
            bool wake;
            if (candidate->waiting_on != NULL) {
                wake = *(candidate->waiting_on);
            } else {
                wake = g_tick_count >= candidate->wake_tick;
            }
            if (wake) {
                candidate->blocked = false;
                candidate->waiting_on = NULL;
            }
        }
        if (!candidate->blocked) {
            next = i;
            break;
        }
    }
    task* prev_task = &g_tasks[prev];
    bool prev_runnable = prev_task->used && !prev_task->blocked && (prev_task->affinity & my_bit) != 0;
    if (next < 0 || next == prev) {
        if (prev_runnable) {
            restore_interrupts(saved_flags);  // no switch happening - nothing else will re-enable IF
            return;  // nothing else runnable right now - keep running prev
        }
        next = cpu->idle_task;
        if (next < 0 || next == prev) {  // no idle task yet (boot, before scheduler_start_idle())
            restore_interrupts(saved_flags);
            return;
        }
    }
    // Under the big kernel lock: no other CPU can see prev's slot as free
    // (on_cpu == -1) until this CPU has left its stack and released the
    // lock somewhere further down the line.
    prev_task->on_cpu = -1;
    task* next_task = &g_tasks[next];
    next_task->on_cpu = me;
    cpu->current_task = next;
    next_task->quantum_left = next_task->priority;
    // Safe before the stack switch: every address space shares PDPT[0]/[1].
    load_cr3(next_task->cr3);
    if (next_task->kernel_stack_top != 0) {
        smp_set_rsp0(next_task->kernel_stack_top);
    }
    // The kernel never uses x87/SSE, so the registers still hold prev's
    // ring3 state - and from here on, next's.
    fpu_save(prev_task->fpu_state);
    fpu_restore(next_task->fpu_state);
    syslat_switch_out(prev_task);
    syslat_interrupt_switch();
    switch_context(&prev_task->saved_rsp, next_task->saved_rsp);
    // Resumes here once some other task switches back.
    syslat_switch_in(prev_task);
}

bool task_switch_wanted(int cpu) {
    cpu_state* c = &g_cpus[cpu];
    uint32_t bit = 1u << cpu;
    int current = c->current_task;
    if (current < 0) {
        return true;
    }
    task* cur = &g_tasks[current];
    if (!cur->used || cur->blocked || cur->is_idle || (cur->affinity & bit) == 0) {
        return true;  // it can't (or shouldn't) keep this CPU
    }
    // The same candidates yield() would accept, minus the current task.
    for (int i = 0; i < g_task_count; i++) {
        task* t = &g_tasks[i];
        if (i == current || !t->used || t->is_idle || (t->affinity & bit) == 0 || t->on_cpu >= 0) {
            continue;
        }
        if (!t->blocked) {
            return true;
        }
        bool wake = t->waiting_on != NULL ? *(t->waiting_on) : g_tick_count >= t->wake_tick;
        if (wake) {
            return true;
        }
    }
    return false;
}

bool task_set_affinity(int task_index, uint32_t mask) {
    if (task_index < 0 || task_index >= MAX_TASKS || !g_tasks[task_index].used || g_tasks[task_index].is_idle) {
        return false;
    }
    mask = mask & g_online_cpu_mask;
    if (mask == 0) {
        return false;
    }
    g_tasks[task_index].affinity = mask;
    if (task_index == g_current_task && (mask & (1u << cpu_index())) == 0) {
        yield();  // migrate now: some allowed CPU picks it up from here
    }
    return true;
}

// Called from the timer ISR (interrupts already off, EOI already sent) in
// place of a bare yield(): charges the tick to whoever was running, and
// only preempts once that task's quantum is used up. A task that blocked
// itself or exited (used=false) calls yield() on its own right after, so
// skipping the preemption here never strands it.
void scheduler_tick(void) {
    task* current = &g_tasks[g_current_task];
    current->ticks_run = current->ticks_run + 1;
    if (current->quantum_left > 1) {
        current->quantum_left = current->quantum_left - 1;
        return;
    }
    yield();
}

// Takes effect from the task's next quantum refill, never mid-quantum.
bool task_set_priority(int task_index, uint64_t priority) {
    if (task_index < 0 || task_index >= MAX_TASKS || !g_tasks[task_index].used) {
        return false;
    }
    if (priority < TASK_PRIORITY_MIN || priority > TASK_PRIORITY_MAX) {
        return false;
    }
    g_tasks[task_index].priority = (uint8_t) priority;
    return true;
}

// Checks once per timer tick, sleeping in between - not a busy yield()
// loop: with SMP a spinning joiner would keep a whole CPU (and the big
// kernel lock, on every yield) busy while the thread it waits for needs
// them. (The blocked/waiting_on mechanism would need the target's `used`
// to go true -> FALSE, the inverse of its "wake once true" convention.)
// Returns once the target task has exited (or immediately if it
// already had, or was never valid).
void thread_join(int target_task_index) {
    if (target_task_index < 0 || target_task_index >= MAX_TASKS) {
        return;
    }
    while (g_tasks[target_task_index].used) {
        sleep_ticks(1);
    }
}

// Blocks until the event is signaled - reuses yield()'s existing
// waiting_on convention (wakes when *waiting_on becomes true), same shape
// channel_receive()/io_request_wait() already use. The blocked+waiting_on
// pair is disable_interrupts()-protected for the same reason yield()'s own
// critical section is (see its comment): a timer IRQ landing between the
// two writes would re-enter yield() with this task already marked blocked
// but still pointing at a STALE waiting_on from a previous, different
// wait - the wrap-around self-scan case in yield() could then read that
// stale pointer and wake this task prematurely/incorrectly.
void event_wait(int index) {
    while (index >= 0 && index < EVENT_SLOTS && !g_events[index].signaled) {
        uint64_t saved_flags = disable_interrupts();
        task* self = &g_tasks[g_current_task];
        self->blocked = true;
        self->waiting_on = &g_events[index].signaled;
        restore_interrupts(saved_flags);
        yield();
    }
}

// Real mutual exclusion: an atomic (disable_interrupts()-protected)
// test-and-set, retried via a cooperative yield() on contention rather
// than a hot spin - the same atomicity pattern frames.c's alloc_frame()
// was fixed with this session, applied here from the start rather than
// found as a bug later.
void mutex_lock(int index) {
    if (index < 0 || index >= MUTEX_SLOTS) {
        return;
    }
    for (;;) {
        uint64_t saved_flags = disable_interrupts();
        if (!g_mutexes[index].locked) {
            g_mutexes[index].locked = true;
            g_mutexes[index].owner_task = g_current_task;
            restore_interrupts(saved_flags);
            return;
        }
        restore_interrupts(saved_flags);
        yield();
    }
}

void mutex_unlock(int index) {
    if (index < 0 || index >= MUTEX_SLOTS) {
        return;
    }
    uint64_t saved_flags = disable_interrupts();
    g_mutexes[index].locked = false;
    g_mutexes[index].owner_task = -1;
    restore_interrupts(saved_flags);
}

// Blocks until the timer's own stored deadline - reuses the exact
// wake_tick blocking path sleep_ticks() already uses (waiting_on stays
// NULL, yield() compares g_tick_count itself), just against a real
// object's stored deadline instead of a fresh relative one.
// disable_interrupts()-protected blocked/waiting_on/wake_tick writes - see
// event_wait()'s own comment above for why.
void timer_wait(int index) {
    if (index < 0 || index >= TIMER_SLOTS) {
        return;
    }
    uint64_t saved_flags = disable_interrupts();
    task* self = &g_tasks[g_current_task];
    self->blocked = true;
    self->waiting_on = NULL;
    self->wake_tick = g_timers[index].wake_tick;
    restore_interrupts(saved_flags);
    yield();
}

// The generic form of the blocking waits below: blocks the calling task
// until *flag becomes true, via yield()'s waiting_on wake check.
void wait_until_true(volatile bool* flag) {
    while (!*flag) {
        uint64_t saved_flags = disable_interrupts();
        task* self = &g_tasks[g_current_task];
        self->blocked = true;
        self->waiting_on = (bool*) flag;
        restore_interrupts(saved_flags);
        yield();
    }
}

void sleep_ticks(uint64_t ticks) {
    uint64_t saved_flags = disable_interrupts();
    task* self = &g_tasks[g_current_task];
    self->blocked = true;
    self->wake_tick = g_tick_count + ticks;
    restore_interrupts(saved_flags);
    yield();
}

uint64_t channel_receive(int channel_index) {
    while (!channel_has_message(channel_index)) {
        uint64_t saved_flags = disable_interrupts();
        task* self = &g_tasks[g_current_task];
        self->blocked = true;
        self->waiting_on = &g_channels[channel_index].full;
        restore_interrupts(saved_flags);
        yield();
    }
    uint64_t value = 0;
    channel_take_msg(channel_index, &value, sizeof(value));
    return value;
}

// Faza I point 8 item 4: same blocking-wait shape as channel_receive()
// above, but hands back the real structured payload instead of
// interpreting it as one uint64_t.
uint32_t channel_receive_msg(int channel_index, void* buf, uint32_t max_len) {
    while (!channel_has_message(channel_index)) {
        uint64_t saved_flags = disable_interrupts();
        task* self = &g_tasks[g_current_task];
        self->blocked = true;
        self->waiting_on = &g_channels[channel_index].full;
        restore_interrupts(saved_flags);
        yield();
    }
    return channel_take_msg(channel_index, buf, max_len);
}

void io_request_wait(int slot_index) {
    while (!g_io_requests[slot_index].done) {
        uint64_t saved_flags = disable_interrupts();
        task* self = &g_tasks[g_current_task];
        self->blocked = true;
        self->waiting_on = &g_io_requests[slot_index].done;
        restore_interrupts(saved_flags);
        yield();
    }
}

void net_ping_request_wait(int slot_index) {
    while (!g_net_ping_requests[slot_index].done) {
        uint64_t saved_flags = disable_interrupts();
        task* self = &g_tasks[g_current_task];
        self->blocked = true;
        self->waiting_on = &g_net_ping_requests[slot_index].done;
        restore_interrupts(saved_flags);
        yield();
    }
}

void net_tcp_request_wait(int slot_index) {
    while (!g_net_tcp_requests[slot_index].done) {
        uint64_t saved_flags = disable_interrupts();
        task* self = &g_tasks[g_current_task];
        self->blocked = true;
        self->waiting_on = &g_net_tcp_requests[slot_index].done;
        restore_interrupts(saved_flags);
        yield();
    }
}

void wifi_request_wait(int slot_index) {
    while (!g_wifi_requests[slot_index].done) {
        uint64_t saved_flags = disable_interrupts();
        task* self = &g_tasks[g_current_task];
        self->blocked = true;
        self->waiting_on = &g_wifi_requests[slot_index].done;
        restore_interrupts(saved_flags);
        yield();
    }
}

// Demo tasks proving real switching: task1/2 cooperative, task3 a tight
// busy loop (no yield) for its first TASK3_SPIN_TICKS ticks, task4 sleeps
// 50 ticks between increments.

uint64_t g_task1_ticks;
uint64_t g_task2_ticks;
uint64_t g_task3_ticks;
uint64_t g_task4_ticks;

void task1_entry(void) {
    for (;;) {
        g_task1_ticks = g_task1_ticks + 1;
        yield();
    }
}

void task2_entry(void) {
    for (;;) {
        g_task2_ticks = g_task2_ticks + 1;
        yield();
    }
}

// The preemption demo needs a stretch that never yields - task1/2's
// counters still advancing meanwhile prove the timer took the CPU away.
// A spin that never ends kept CPU 0 about half busy for the whole boot,
// so it stops after a second (100 ticks) and sleeps from then on;
// `tasks` shows its count frozen and task1/2's still growing.
#define TASK3_SPIN_TICKS 100

void task3_entry(void) {
    uint64_t start = g_tick_count;
    while (g_tick_count - start < TASK3_SPIN_TICKS) {
        g_task3_ticks = g_task3_ticks + 1;
        // Never yields, but a kernel loop holding the big kernel lock
        // must offer it: otherwise the other CPUs' syscalls each wait up
        // to a whole timer tick.
        bkl_yield_point();
    }
    for (;;) {
        sleep_ticks(100000);
    }
}

void task4_entry(void) {
    for (;;) {
        g_task4_ticks = g_task4_ticks + 1;
        sleep_ticks(50);
    }
}

// Isolation demo: two processes map the same vaddr, each to its own
// frame - proves per-process isolation if they never see each other's value.

uint64_t g_demo_vaddr = 0x80000000;
uint32_t g_proc_a_value;
uint32_t g_proc_b_value;
uint64_t g_proc_a_phys;
uint64_t g_proc_b_phys;

void proc_a_entry(void) {
    void* frame = alloc_frame();
    map_page_in(g_tasks[g_current_task].cr3, g_demo_vaddr, (uint64_t) frame, 0x06 | PAGE_NX);
    uint32_t* p = (uint32_t*) g_demo_vaddr;
    *p = 0xAAAAAAAA;
    for (;;) {
        g_proc_a_value = *p;
        g_proc_a_phys = translate_in(g_tasks[g_current_task].cr3, g_demo_vaddr);
        yield();
    }
}

void proc_b_entry(void) {
    void* frame = alloc_frame();
    map_page_in(g_tasks[g_current_task].cr3, g_demo_vaddr, (uint64_t) frame, 0x06 | PAGE_NX);
    uint32_t* p = (uint32_t*) g_demo_vaddr;
    *p = 0xBBBBBBBB;
    for (;;) {
        g_proc_b_value = *p;
        g_proc_b_phys = translate_in(g_tasks[g_current_task].cr3, g_demo_vaddr);
        yield();
    }
}

// IPC demo: blocked on channel_receive() since boot; shell's `send`
// command is the sender.

int g_channel_demo;
bool g_receiver_got_message;
uint64_t g_receiver_value;

int g_ring3_channel_demo;
int g_ring3_pipe_demo;

void proc_receiver_entry(void) {
    uint64_t value = channel_receive(g_channel_demo);
    g_receiver_value = value;
    g_receiver_got_message = true;
    for (;;) {
        yield();
    }
}
