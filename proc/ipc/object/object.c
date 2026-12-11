// Kernel object table + per-process handle tables (NT-style). Ring3
// code only ever sees a small integer handle, never a raw object index.

#include "object.h"
#include "../timer/timer.h"
#include "../event/event.h"
#include "../mutex/mutex.h"
#include "../../../kernel/audio/audio.h"
#include "../shared_memory/shared_memory.h"

kernel_object g_objects[OBJECT_SLOTS];
int g_object_count;

handle g_handle_tables[MAX_PROCESSES][HANDLES_PER_PROCESS];

// Save/restore IF - same established pattern kernel/mm/frames/frames.c's
// alloc_frame()/kernel/mm/heap/heap.c's kalloc() use, for the identical
// bug class ([[project_mouse_keyboard_race_bug]]): a scan-then-mutate
// free-slot search with no atomicity. Every caller here runs from a
// syscall handler, so two different processes' syscalls (one interrupted
// mid-scan, a preempting timer tick handing control to the other before
// the first ever sets used=true) could both claim the SAME object or
// handle slot - aliasing two unrelated kernel objects, or two unrelated
// processes' handle tables, onto one shared slot.
static uint64_t disable_interrupts(void) {
    uint64_t saved_flags;
    __asm__ volatile("pushfq\n\tpop %0\n\tcli" : "=r"(saved_flags) : : "memory");
    return saved_flags;
}

static void restore_interrupts(uint64_t saved_flags) {
    __asm__ volatile("push %0\n\tpopfq" : : "r"(saved_flags) : "memory", "cc");
}

int alloc_object(int type, int data_index) {
    uint64_t saved_flags = disable_interrupts();
    int i = 0;
    while (i < OBJECT_SLOTS) {
        if (!g_objects[i].used) {
            g_objects[i].used = true;
            g_objects[i].type = type;
            g_objects[i].data_index = data_index;
            g_object_count = g_object_count + 1;
            restore_interrupts(saved_flags);
            return i;
        }
        i = i + 1;
    }
    restore_interrupts(saved_flags);
    return -1;
}

void free_object(int object_index) {
    uint64_t saved_flags = disable_interrupts();
    // A Timer/Event/Mutex object owns a slot in its own fixed table -
    // give it back. Real bug found 2026-12-06: these slots were never
    // released, so after TIMER_SLOTS (8) timers had ever been created,
    // every timer_create() in the system failed and gt_sleep_ticks()
    // silently stopped sleeping (same for events and mutexes).
    kernel_object* obj = &g_objects[object_index];
    if (obj->type == OBJ_TIMER && obj->data_index >= 0 && obj->data_index < TIMER_SLOTS) {
        g_timers[obj->data_index].used = false;
    } else if (obj->type == OBJ_EVENT && obj->data_index >= 0 && obj->data_index < EVENT_SLOTS) {
        g_events[obj->data_index].used = false;
    } else if (obj->type == OBJ_MUTEX && obj->data_index >= 0 && obj->data_index < MUTEX_SLOTS) {
        g_mutexes[obj->data_index].used = false;
    } else if (obj->type == OBJ_AUDIO_STREAM) {
        audio_stream_close(obj->data_index);  // closed, or its process exited: the sound stops
    } else if (obj->type == OBJ_AUDIO_RECORDER) {
        audio_record_close(obj->data_index);
    }
    g_objects[object_index].used = false;
    g_object_count = g_object_count - 1;
    if (obj->type == OBJ_SHARED_MEMORY) {
        shared_memory_object_freed(obj->data_index);  // after used=false: it may have been the last reference
    }
    restore_interrupts(saved_flags);
}

int alloc_handle(int process_index, int object_index, int rights) {
    uint64_t saved_flags = disable_interrupts();
    int i = 0;
    while (i < HANDLES_PER_PROCESS) {
        if (!g_handle_tables[process_index][i].used) {
            g_handle_tables[process_index][i].used = true;
            g_handle_tables[process_index][i].object_index = object_index;
            g_handle_tables[process_index][i].rights = rights;
            restore_interrupts(saved_flags);
            return i;
        }
        i = i + 1;
    }
    restore_interrupts(saved_flags);
    return -1;
}

// An object lives as long as any handle, in any process, names it: syscall
// 83/84 grants put one object behind several handles, and freeing it with
// the first close let the slot be reused while the other handle still
// pointed at it - that handle then reached whoever got the slot next (a
// socket: someone else's TCP stream). The tables are counted, not a
// stored count, so nothing can drift out of step (8 x 64 entries).
bool handle_close(int process_index, int handle_index) {
    uint64_t saved_flags = disable_interrupts();
    int object_index = g_handle_tables[process_index][handle_index].object_index;
    g_handle_tables[process_index][handle_index].used = false;
    for (int p = 0; p < MAX_PROCESSES; p++) {
        for (int h = 0; h < HANDLES_PER_PROCESS; h++) {
            if (g_handle_tables[p][h].used && g_handle_tables[p][h].object_index == object_index) {
                restore_interrupts(saved_flags);
                return false;
            }
        }
    }
    restore_interrupts(saved_flags);
    return true;
}

int object_from_handle(int process_index, int handle_index, int type, int required_rights) {
    if (process_index < 0 || handle_index < 0 || handle_index >= HANDLES_PER_PROCESS) {
        return -1;
    }
    handle* h = &g_handle_tables[process_index][handle_index];
    if (!h->used || (h->rights & required_rights) != required_rights) {
        return -1;
    }
    kernel_object* obj = &g_objects[h->object_index];
    if (!obj->used || obj->type != type) {
        return -1;
    }
    return obj->data_index;
}
