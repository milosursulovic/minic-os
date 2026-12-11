#include "thread.h"
#include "../../sched/task.h"
#include "../../mm/frames/frames.h"
#include "../../mm/paging/paging.h"
#include "../../mm/ustack/ustack.h"
#include "../../../proc/ipc/object/object.h"
#include "../../../proc/process.h"
#include "../../isr/isr.h"

// Save/restore IF - same established pattern proc/process.c's
// spawn_process() and kernel/syscall/handlers/fork.c's syscall_fork()
// use, and for the identical real bug: create_task_with_cr3() makes the
// new task schedulable (used=true) the instant it returns, but this
// function still has several steps left (ring3_entry_vaddr,
// ring3_user_stack_top, process_index, handle) before it's safe for that
// task to actually run - a preemption landing in that gap would let the
// scheduler resume it with ring3_entry_vaddr still 0, which yield() reads
// as "not ring3-capable" and skips its TSS.RSP0 update entirely, leaving
// TSS.RSP0 pointed at whichever task was running before. The new task's
// own first ring3->ring0 transition then pushes its trapframe onto THAT
// other (unrelated, still-live) task's kernel stack - corrupting it.
static uint64_t disable_interrupts(void) {
    uint64_t saved_flags;
    __asm__ volatile("pushfq\n\tpop %0\n\tcli" : "=r"(saved_flags) : : "memory");
    return saved_flags;
}

static void restore_interrupts(uint64_t saved_flags) {
    __asm__ volatile("push %0\n\tpopfq" : : "r"(saved_flags) : "memory", "cc");
}

// Resolves a thread handle in the calling process's own table to its task
// index, requiring `right` on that handle. THREAD_SELF (-1) means the
// calling thread itself, which needs no handle. -1 on any failure.
#define THREAD_SELF ((uint64_t) -1)
static int resolve_thread_handle(uint64_t handle_arg, uint8_t right) {
    if (handle_arg == THREAD_SELF) {
        return g_current_task;
    }
    int caller_process = g_tasks[g_current_task].process_index;
    if (caller_process < 0) {
        return -1;
    }
    if (handle_arg >= HANDLES_PER_PROCESS) {
        return -1;
    }
    handle* h = &g_handle_tables[caller_process][handle_arg];
    if (!h->used || (h->rights & right) == 0) {
        return -1;
    }
    kernel_object* obj = &g_objects[h->object_index];
    if (obj->type != OBJ_THREAD) {
        return -1;
    }
    return obj->data_index;
}

// Real Thread object (Faza I point 3) - a second task sharing the
// calling process's own cr3 (create_task_with_cr3 already accepts an
// arbitrary cr3 - no scheduler changes needed), given its own growable
// stack in a slot since that can't be shared. See object.h's OBJ_THREAD
// and kernel/mm/ustack/ustack.h.
bool syscall_thread(uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t* result) {
    (void) a2;
    (void) a3;
    if (num == 71) {
        int caller_process = g_tasks[g_current_task].process_index;
        if (caller_process < 0) {
            *result = (uint64_t) -1;
            return true;
        }
        process* p = &g_processes[caller_process];

        uint64_t saved_flags = disable_interrupts();

        int task_index = create_task_with_cr3(&process_entry_trampoline, p->cr3);
        if (task_index < 0) {
            restore_interrupts(saved_flags);
            *result = (uint64_t) -1;
            return true;
        }
        // A growable stack in its own slot (kernel/mm/ustack/ustack.h). A
        // slot freed by an exited thread still has its top page mapped.
        int slot = ustack_thread_slot_alloc(caller_process);
        uint64_t stack_vaddr = slot >= 0 ? ustack_thread_top_page(slot) : 0;
        if (slot < 0 || (translate_in(p->cr3, stack_vaddr) == 0 && !ustack_map_top(p->cr3, stack_vaddr))) {
            ustack_thread_slot_free(caller_process, slot);
            g_tasks[task_index].used = false;
            restore_interrupts(saved_flags);
            *result = (uint64_t) -1;
            return true;
        }
        g_tasks[task_index].ustack_slot = slot;
        g_tasks[task_index].ring3_entry_vaddr = a1;
        g_tasks[task_index].ring3_user_stack_top = stack_vaddr + 4096;
        g_tasks[task_index].process_index = caller_process;
        g_tasks[task_index].affinity = g_tasks[g_current_task].affinity;  // inherits its creator's
        int obj = alloc_object(OBJ_THREAD, task_index);
        if (obj < 0) {
            ustack_thread_slot_free(caller_process, slot);
            g_tasks[task_index].used = false;
            restore_interrupts(saved_flags);
            *result = (uint64_t) -1;
            return true;
        }
        // RIGHT_WRITE = may change this thread's scheduling priority (syscall 106).
        int h = alloc_handle(caller_process, obj, RIGHT_QUERY | RIGHT_WRITE);
        if (h < 0) {
            free_object(obj);
            ustack_thread_slot_free(caller_process, slot);
            g_tasks[task_index].used = false;
            restore_interrupts(saved_flags);
            *result = (uint64_t) -1;
            return true;
        }
        restore_interrupts(saved_flags);
        *result = (uint64_t) h;
        return true;
    }
    if (num == 72) {
        int caller_process = g_tasks[g_current_task].process_index;
        if (caller_process < 0) {
            *result = (uint64_t) -1;
            return true;
        }
        int handle_idx = (int) a1;
        if (handle_idx < 0 || handle_idx >= HANDLES_PER_PROCESS) {
            *result = (uint64_t) -1;
            return true;
        }
        handle* h = &g_handle_tables[caller_process][handle_idx];
        if (!h->used) {
            *result = (uint64_t) -1;
            return true;
        }
        kernel_object* obj = &g_objects[h->object_index];
        if (obj->type != OBJ_THREAD) {
            *result = (uint64_t) -1;
            return true;
        }
        thread_join(obj->data_index);
        *result = 0;
        return true;
    }
    if (num == 73) {
        // Deliberately narrower than syscall 12 (process_exit): no
        // free_address_space, no handle-table teardown - other threads
        // (or the main thread) may still be using both. A process exiting
        // while a spawned thread is still alive is a stated, out-of-scope
        // limitation for this first pass, same category as the already-
        // tracked stuck-respawn bug.
        // Same disable_interrupts() protection as the block above (and
        // syscall 12's own exit path) - used=false is shared scheduler
        // state yield()'s round-robin scan reads.
        uint64_t saved_flags = disable_interrupts();
        ustack_thread_slot_free(g_tasks[g_current_task].process_index, g_tasks[g_current_task].ustack_slot);
        g_tasks[g_current_task].used = false;
        restore_interrupts(saved_flags);
        yield();
        *result = 0;  // never actually reached
        return true;
    }
    if (num == 106) {
        // thread_set_priority(handle or THREAD_SELF, priority 1-8)
        int task_index = resolve_thread_handle(a1, RIGHT_WRITE);
        *result = (task_index >= 0 && task_set_priority(task_index, a2)) ? 0 : (uint64_t) -1;
        return true;
    }
    if (num == 107) {
        // thread_query(handle or THREAD_SELF, field): 0 = priority,
        // 1 = ticks_run (CPU time in timer ticks), 2 = state
        // (0 runnable, 1 blocked, 2 exited), 3 = CPU affinity mask,
        // 4 = the CPU it's running on (-1 if none), 5 = its task index
        // (what handle_grant, syscall 83, takes as its target).
        int task_index = resolve_thread_handle(a1, RIGHT_QUERY);
        if (task_index < 0) {
            *result = (uint64_t) -1;
            return true;
        }
        task* t = &g_tasks[task_index];
        if (a2 == 0) {
            *result = t->priority;
        } else if (a2 == 1) {
            *result = t->ticks_run;
        } else if (a2 == 2) {
            *result = !t->used ? 2 : (t->blocked ? 1 : 0);
        } else if (a2 == 3) {
            *result = t->affinity & g_online_cpu_mask;
        } else if (a2 == 4) {
            *result = (uint64_t) (int64_t) t->on_cpu;  // -1 = not running right now
        } else if (a2 == 5) {
            *result = (uint64_t) task_index;
        } else {
            *result = (uint64_t) -1;
        }
        return true;
    }
    if (num == 131) {
        // thread_set_affinity(handle or THREAD_SELF, cpu mask) - Faza I
        // point 1. Restricting the caller itself off its current CPU
        // migrates it before this returns.
        int task_index = resolve_thread_handle(a1, RIGHT_WRITE);
        *result = (task_index >= 0 && task_set_affinity(task_index, (uint32_t) a2)) ? 0 : (uint64_t) -1;
        return true;
    }
    if (num == 132) {
        // cpu_info(field): 0 = CPUs online, 1 = the CPU this call runs
        // on, 2 = mask of online CPUs, 3 = timer ticks taken by all CPUs
        // together (the BSP's PIT ticks plus every AP's LAPIC ticks) -
        // the denominator for a process's share of CPU time, since
        // ticks_run is charged from the same ticks. 4 = timer ticks taken
        // by CPU a2 alone, 5 = how many of those found it halted (idle).
        if (a1 == 0) {
            *result = (uint64_t) g_cpu_count;
        } else if (a1 == 1) {
            *result = (uint64_t) cpu_index();
        } else if (a1 == 2) {
            *result = g_online_cpu_mask;
        } else if (a1 == 3) {
            uint64_t total = g_tick_count;
            for (int c = 1; c < g_cpu_count; c++) {
                total += g_cpus[c].timer_ticks;
            }
            *result = total;
        } else if ((a1 == 4 || a1 == 5) && a2 < (uint64_t) g_cpu_count) {
            cpu_state* c = &g_cpus[a2];
            if (a1 == 5) {
                *result = c->idle_ticks;
            } else {
                *result = a2 == 0 ? g_tick_count : c->timer_ticks;
            }
        } else {
            *result = (uint64_t) -1;
        }
        return true;
    }
    return false;
}
