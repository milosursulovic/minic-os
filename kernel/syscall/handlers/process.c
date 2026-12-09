#include "process.h"
#include "../user_ptr.h"
#include "common.h"
#include "../../sched/task.h"
#include "../../../proc/process.h"
#include "../../../proc/ipc/object/object.h"
#include "../../../proc/ipc/aio/aio.h"
#include "../../fs/vfs/vfs.h"
#include "../../mm/paging/paging.h"
#include "../../lib/rand.h"
#include "../../security/exec_sign/exec_sign.h"
#include "../../services/service_manager.h"

#pragma GCC visibility push(hidden)
extern uint8_t g_hello_service_prog_start;
extern uint8_t g_hello_service_prog_end;
#pragma GCC visibility pop

// Index 0 is the one fixed compile-time entry; indices 1+ map to
// runtime-registered slots (register_service, syscall 14) - the
// registry isn't only the compile-time table anymore.
#define REGISTERED_SERVICE_SLOTS 4
#define REGISTERED_SERVICE_MAX_BYTES 16384

static uint8_t g_registered_service_buf[REGISTERED_SERVICE_SLOTS][REGISTERED_SERVICE_MAX_BYTES];
static uint32_t g_registered_service_len[REGISTERED_SERVICE_SLOTS];
static bool g_registered_service_used[REGISTERED_SERVICE_SLOTS];

// Save/restore IF - same established pattern kernel/mm/frames/frames.c's
// alloc_frame()/proc/process.c's spawn_process() use. Real bug this
// closes (found stress-testing item 10's own fix): process_exit() below
// used to set g_processes[caller_process].used=false, THEN re-read
// .cr3 off the same struct to free it - a timer-ISR preemption in
// between let a respawn win this now-"free" proc_index slot and
// overwrite .cr3 with its OWN cr3 before the old task resumed, so
// free_address_space() ended up freeing the NEW process's address
// space instead of the old one's, while it was already running -
// corrupting an unrelated live process's memory the moment a freed
// frame got reused. Wrapping the whole teardown closes the window the
// same way spawn_process()'s own registration was closed.
static uint64_t disable_interrupts(void) {
    uint64_t saved_flags;
    __asm__ volatile("pushfq\n\tpop %0\n\tcli" : "=r"(saved_flags) : : "memory");
    return saved_flags;
}

static void restore_interrupts(uint64_t saved_flags) {
    __asm__ volatile("push %0\n\tpopfq" : : "r"(saved_flags) : "memory", "cc");
}

// Not a static array of &symbol pointers - that needs an absolute 64-bit
// relocation the ELF32 build container can't represent.
static bool builtin_program_bounds(int index, uint8_t** start_out, uint8_t** end_out) {
    if (index == 0) {
        *start_out = &g_hello_service_prog_start;
        *end_out = &g_hello_service_prog_end;
        return true;
    }
    int slot = index - 1;
    if (slot >= 0 && slot < REGISTERED_SERVICE_SLOTS && g_registered_service_used[slot]) {
        *start_out = &g_registered_service_buf[slot][0];
        *end_out = &g_registered_service_buf[slot][g_registered_service_len[slot]];
        return true;
    }
    return false;
}

// Syscall 146's output - mirrored by proc/gui_toolkit/process.h's
// gt_process_info.
typedef struct __attribute__((packed)) {
    uint32_t pid;
    uint8_t uid;
    uint8_t state;      // 0 running on a CPU now, 1 ready, 2 waiting (every thread blocked)
    uint8_t sandboxed;  // runs under a sandbox policy (loaded from disk)
    uint8_t critical;   // init / desktop: process_kill refuses
    uint8_t service;    // owned by the service manager
    uint8_t reserved;
    uint16_t threads;
    uint32_t pages;     // resident 4KB pages of its own (count_private_pages)
    uint64_t cpu_ticks; // timer ticks charged to its threads, all CPUs
    char name[PROCESS_NAME_MAX];
} process_info_out;

static bool process_is_sandboxed(int process_index) {
    for (int h = 0; h < HANDLES_PER_PROCESS; h++) {
        handle* hd = &g_handle_tables[process_index][h];
        if (hd->used && g_objects[hd->object_index].type == OBJ_SANDBOX) {
            return true;
        }
    }
    return false;
}

// Syscall 146: 1 with *out filled if process slot `slot` is in use, 0 if
// it's free, -1 past the last slot (so a caller can walk 0, 1, 2, ...).
static uint64_t process_info(int slot, process_info_out* out) {
    if (slot < 0 || slot >= MAX_PROCESSES) {
        return (uint64_t) -1;
    }
    process* p = &g_processes[slot];
    if (slot >= g_process_count || !p->used) {
        return 0;
    }
    out->pid = p->pid;
    out->uid = p->uid;
    out->sandboxed = process_is_sandboxed(slot) ? 1 : 0;
    out->critical = p->critical ? 1 : 0;
    out->service = service_owns_process(slot) ? 1 : 0;
    out->reserved = 0;
    out->pages = count_private_pages(p->cr3);
    uint16_t threads = 0;
    uint64_t ticks = 0;
    bool running = false;
    bool runnable = false;
    for (int t = 0; t < g_task_count; t++) {
        task* k = &g_tasks[t];
        if (!k->used || k->process_index != slot) {
            continue;
        }
        threads++;
        ticks += k->ticks_run;
        running = running || k->on_cpu >= 0;
        runnable = runnable || !k->blocked;
    }
    out->threads = threads;
    out->cpu_ticks = ticks;
    out->state = running ? 0 : (runnable ? 1 : 2);
    int i = 0;
    while (i < PROCESS_NAME_MAX - 1 && p->name[i] != '\0') {
        out->name[i] = p->name[i];
        i++;
    }
    while (i < PROCESS_NAME_MAX) {
        out->name[i++] = '\0';
    }
    return 1;
}

// Syscall 147: ends the process with this pid. 0 on success; -1 no such
// process, -2 critical (init/desktop), -3 a service (stop it through the
// service manager, which would otherwise restart it or later act on a
// reused slot), -4 another user's process (only root may), -5 the
// caller itself (that's process_exit, syscall 12).
static uint64_t process_kill(uint32_t pid) {
    int caller = g_tasks[g_current_task].process_index;
    int target = process_index_of_pid(pid);
    if (target < 0) {
        return (uint64_t) -1;
    }
    if (g_processes[target].critical) {
        return (uint64_t) -2;
    }
    if (service_owns_process(target)) {
        return (uint64_t) -3;
    }
    if (caller >= 0 && g_processes[caller].uid != 0 && g_processes[caller].uid != g_processes[target].uid) {
        return (uint64_t) -4;
    }
    if (target == caller) {
        return (uint64_t) -5;
    }
    process_terminate(target);
    return 0;
}

bool syscall_process(uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t* result) {
    if (num == 146) {
        *result = user_ptr(a2) ? process_info((int) a1, (process_info_out*) a2) : (uint64_t) -1;
        return true;
    }
    if (num == 147) {
        *result = process_kill((uint32_t) a1);
        return true;
    }
    if (num == 3) {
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
        if (!g_handle_tables[caller_process][handle_idx].used) {
            *result = (uint64_t) -1;
            return true;
        }
        if ((g_handle_tables[caller_process][handle_idx].rights & RIGHT_QUERY) == 0) {
            *result = (uint64_t) -1;
            return true;
        }
        int obj_index = g_handle_tables[caller_process][handle_idx].object_index;
        if (g_objects[obj_index].type == OBJ_PROCESS) {
            int proc_idx = g_objects[obj_index].data_index;
            if (!g_processes[proc_idx].used) {
                *result = (uint64_t) -1;  // exited
                return true;
            }
            *result = (uint64_t) g_processes[proc_idx].task_index;
            return true;
        }
        *result = (uint64_t) -1;
        return true;
    }
    if (num == 6) {
        if (!user_ptr(a1)) {
            *result = (uint64_t) -1;
            return true;
        }
        char* path = (char*) a1;
        int proc_index = spawn_process_from_path(path, a2, a3, 1);
        if (proc_index < 0) {
            *result = (uint64_t) -1;
            return true;
        }
        *result = (uint64_t) g_processes[proc_index].task_index;
        return true;
    }
    if (num == 10) {
        int caller_process = g_tasks[g_current_task].process_index;
        if (caller_process < 0) {
            *result = (uint64_t) -1;
            return true;
        }
        int target_task = (int) a1;
        if (target_task < 0 || target_task >= g_task_count) {
            *result = (uint64_t) -1;
            return true;
        }
        int target_process = g_tasks[target_task].process_index;
        if (target_process < 0) {
            *result = (uint64_t) -1;
            return true;
        }
        int obj_index = alloc_object(OBJ_PROCESS, target_process);
        if (obj_index < 0) {
            *result = (uint64_t) -1;
            return true;
        }
        int granted_rights = ((int) a2) & RIGHT_QUERY;
        int handle_idx = alloc_handle(caller_process, obj_index, granted_rights);
        if (handle_idx < 0) {
            *result = (uint64_t) -1;
            return true;
        }
        *result = (uint64_t) handle_idx;
        return true;
    }
    if (num == 11) {
        uint8_t* start;
        uint8_t* end;
        if (!builtin_program_bounds((int) a1, &start, &end)) {
            *result = (uint64_t) -1;
            return true;
        }
        uint64_t load_vaddr = randomize_load_vaddr(BUILTIN_LOAD_BASE);
        // Faza I point 14, item 17: index 0 is the one fixed compile-time
        // entry (trusted builtin, unsandboxed, same as every other
        // kmain.c-spawned program). Indices 1+ are runtime-registered
        // slots that already passed exec_sign_verify() at registration
        // time (syscall 14, below) - sandbox them, same as any other
        // signature-verified spawn.
        bool sandboxed = (int) a1 != 0;
        int proc_index = spawn_process(start, end, load_vaddr, load_vaddr + 0x20000, sandboxed, NULL);
        if (proc_index < 0) {
            *result = (uint64_t) -1;
            return true;
        }
        process_set_name(proc_index, (int) a1 == 0 ? "hello_service" : "registered");
        *result = (uint64_t) g_processes[proc_index].task_index;
        return true;
    }
    if (num == 12) {
        int caller_process = g_tasks[g_current_task].process_index;
        if (caller_process >= 0) {
            process_terminate(caller_process);  // this task included
        } else {
            uint64_t saved_flags = disable_interrupts();
            g_tasks[g_current_task].used = false;
            restore_interrupts(saved_flags);
        }
        yield();
        *result = 0;  // never actually reached - yield() never switches back to an exited task
        return true;
    }
    if (num == 14) {
        if (!user_ptr(a1)) {
            *result = (uint64_t) -1;
            return true;
        }
        char* path = (char*) a1;
        int slot = -1;
        int i = 0;
        while (i < REGISTERED_SERVICE_SLOTS) {
            if (!g_registered_service_used[i]) {
                slot = i;
                break;
            }
            i = i + 1;
        }
        if (slot < 0) {
            *result = (uint64_t) -1;
            return true;
        }
        int caller_process = g_tasks[g_current_task].process_index;
        uint8_t caller_uid = caller_process < 0 ? 0 : g_processes[caller_process].uid;
        int n = vfs_read(path, &g_registered_service_buf[slot][0], REGISTERED_SERVICE_MAX_BYTES, caller_uid);
        if (n < 0) {
            *result = (uint64_t) -1;
            return true;
        }
        // Faza I point 14, item 17: this is a real trust boundary (path
        // was read from writable storage) - verify once, here, at
        // registration time, so spawn_builtin (syscall 11, above) never
        // has to re-check on every later spawn. Overwrite the buffer
        // with just the verified payload (post-header), stripping the
        // signature header out before it's ever treated as executable
        // bytes.
        const uint8_t* payload;
        uint32_t payload_len;
        const uint8_t* manifest_text;
        uint32_t manifest_len;
        if (!exec_sign_verify(&g_registered_service_buf[slot][0], (uint32_t) n, &payload, &payload_len,
                              &manifest_text, &manifest_len)) {
            *result = (uint64_t) -1;
            return true;
        }
        // Registered services keep only their payload and are later run
        // under the default policy - a manifest would be silently dropped,
        // which could GRANT more than it declares. Refused instead.
        if (manifest_text != NULL) {
            *result = (uint64_t) -1;
            return true;
        }
        uint32_t j = 0;
        while (j < payload_len) {
            g_registered_service_buf[slot][j] = payload[j];
            j = j + 1;
        }
        g_registered_service_used[slot] = true;
        g_registered_service_len[slot] = payload_len;
        *result = (uint64_t) (slot + 1);  // index 0 stays reserved for the compile-time entry
        return true;
    }
    if (num == 15) {
        int index = (int) a1;
        int slot = index - 1;
        if (slot < 0 || slot >= REGISTERED_SERVICE_SLOTS) {
            *result = (uint64_t) -1;
            return true;
        }
        if (!g_registered_service_used[slot]) {
            *result = (uint64_t) -1;
            return true;
        }
        g_registered_service_used[slot] = false;
        g_registered_service_len[slot] = 0;
        *result = 0;
        return true;
    }
    if (num == 96) {
        // process_wait - Faza I point 3 item 9: real blocking wait for a
        // whole process, same handle/RIGHT_QUERY/OBJ_PROCESS validation
        // syscall 3 already does, then the same once-per-tick check
        // kernel/sched/task.c's thread_join() uses for threads (on the
        // process's own `used` flag instead of the task's).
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
        if (!g_handle_tables[caller_process][handle_idx].used) {
            *result = (uint64_t) -1;
            return true;
        }
        if ((g_handle_tables[caller_process][handle_idx].rights & RIGHT_QUERY) == 0) {
            *result = (uint64_t) -1;
            return true;
        }
        int obj_index = g_handle_tables[caller_process][handle_idx].object_index;
        if (g_objects[obj_index].type != OBJ_PROCESS) {
            *result = (uint64_t) -1;
            return true;
        }
        int proc_idx = g_objects[obj_index].data_index;
        while (g_processes[proc_idx].used) {
            sleep_ticks(1);  // not a busy yield() - see thread_join()
        }
        *result = 0;
        return true;
    }
    if (num == 49) {
        int caller_process = g_tasks[g_current_task].process_index;
        if (caller_process < 0) {
            *result = (uint64_t) -1;
            return true;
        }
        g_processes[caller_process].uid = (uint8_t) a1;
        *result = 0;
        return true;
    }
    // Per-process environment (Faza I point 3) - always the caller's own;
    // there is deliberately no way to read or write another process's env.
    if (num == 108) {
        // env_get(key, out_buf, out_len) -> value length, or -1
        int caller_process = g_tasks[g_current_task].process_index;
        if (!user_ptr(a1) || !user_buf(a2, a3)) {
            *result = (uint64_t) -1;
            return true;
        }
        *result = (uint64_t) (int64_t) env_get(caller_process, (const char*) a1, (char*) a2, (uint32_t) a3);
        return true;
    }
    if (num == 109) {
        // env_set(key, value) -> 0 / -1; value == 0 unsets key
        int caller_process = g_tasks[g_current_task].process_index;
        if (!user_ptr(a1) || (a2 != 0 && !user_ptr(a2))) {
            *result = (uint64_t) -1;
            return true;
        }
        bool ok = env_set(caller_process, (const char*) a1, (const char*) a2);
        *result = ok ? 0 : (uint64_t) -1;
        return true;
    }
    if (num == 110) {
        // env_entry(index, out_buf, out_len) -> "KEY=VALUE" length, or -1 past the end
        int caller_process = g_tasks[g_current_task].process_index;
        if (!user_buf(a2, a3)) {
            *result = (uint64_t) -1;
            return true;
        }
        *result = (uint64_t) (int64_t) env_entry(caller_process, (int) a1, (char*) a2, (uint32_t) a3);
        return true;
    }
    return false;
}
