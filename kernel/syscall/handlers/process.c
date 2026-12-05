#include "process.h"
#include "common.h"
#include "../../sched/task.h"
#include "../../../proc/process.h"
#include "../../../proc/ipc/object/object.h"
#include "../../../proc/ipc/aio/aio.h"
#include "../../fs/vfs/vfs.h"
#include "../../mm/paging/paging.h"
#include "../../lib/rand.h"
#include "../../security/exec_sign/exec_sign.h"

#pragma GCC visibility push(hidden)
extern u8 g_hello_service_prog_start;
extern u8 g_hello_service_prog_end;
#pragma GCC visibility pop

// Index 0 is the one fixed compile-time entry; indices 1+ map to
// runtime-registered slots (register_service, syscall 14) - the
// registry isn't only the compile-time table anymore.
#define REGISTERED_SERVICE_SLOTS 4
#define REGISTERED_SERVICE_MAX_BYTES 16384

static u8 g_registered_service_buf[REGISTERED_SERVICE_SLOTS][REGISTERED_SERVICE_MAX_BYTES];
static u32 g_registered_service_len[REGISTERED_SERVICE_SLOTS];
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
static u64 disable_interrupts(void) {
    u64 saved_flags;
    __asm__ volatile("pushfq\n\tpop %0\n\tcli" : "=r"(saved_flags) : : "memory");
    return saved_flags;
}

static void restore_interrupts(u64 saved_flags) {
    __asm__ volatile("push %0\n\tpopfq" : : "r"(saved_flags) : "memory", "cc");
}

// Not a static array of &symbol pointers - that needs an absolute 64-bit
// relocation the ELF32 build container can't represent.
static bool builtin_program_bounds(int index, u8** start_out, u8** end_out) {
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

bool syscall_process(u64 num, u64 a1, u64 a2, u64 a3, u64* result) {
    if (num == 3) {
        int caller_process = g_tasks[g_current_task].process_index;
        if (caller_process < 0) {
            *result = (u64) -1;
            return true;
        }
        int handle_idx = (int) a1;
        if (handle_idx < 0 || handle_idx >= HANDLES_PER_PROCESS) {
            *result = (u64) -1;
            return true;
        }
        if (!g_handle_tables[caller_process][handle_idx].used) {
            *result = (u64) -1;
            return true;
        }
        if ((g_handle_tables[caller_process][handle_idx].rights & RIGHT_QUERY) == 0) {
            *result = (u64) -1;
            return true;
        }
        int obj_index = g_handle_tables[caller_process][handle_idx].object_index;
        if (g_objects[obj_index].type == OBJ_PROCESS) {
            int proc_idx = g_objects[obj_index].data_index;
            if (!g_processes[proc_idx].used) {
                *result = (u64) -1;  // exited
                return true;
            }
            *result = (u64) g_processes[proc_idx].task_index;
            return true;
        }
        *result = (u64) -1;
        return true;
    }
    if (num == 6) {
        char* path = (char*) a1;
        int proc_index = spawn_process_from_path(path, a2, a3);
        if (proc_index < 0) {
            *result = (u64) -1;
            return true;
        }
        *result = (u64) g_processes[proc_index].task_index;
        return true;
    }
    if (num == 10) {
        int caller_process = g_tasks[g_current_task].process_index;
        if (caller_process < 0) {
            *result = (u64) -1;
            return true;
        }
        int target_task = (int) a1;
        if (target_task < 0 || target_task >= g_task_count) {
            *result = (u64) -1;
            return true;
        }
        int target_process = g_tasks[target_task].process_index;
        if (target_process < 0) {
            *result = (u64) -1;
            return true;
        }
        int obj_index = alloc_object(OBJ_PROCESS, target_process);
        if (obj_index < 0) {
            *result = (u64) -1;
            return true;
        }
        int granted_rights = ((int) a2) & RIGHT_QUERY;
        int handle_idx = alloc_handle(caller_process, obj_index, granted_rights);
        if (handle_idx < 0) {
            *result = (u64) -1;
            return true;
        }
        *result = (u64) handle_idx;
        return true;
    }
    if (num == 11) {
        u8* start;
        u8* end;
        if (!builtin_program_bounds((int) a1, &start, &end)) {
            *result = (u64) -1;
            return true;
        }
        u64 load_vaddr = randomize_load_vaddr(BUILTIN_LOAD_BASE);
        // Faza I point 14, item 17: index 0 is the one fixed compile-time
        // entry (trusted builtin, unsandboxed, same as every other
        // kmain.c-spawned program). Indices 1+ are runtime-registered
        // slots that already passed exec_sign_verify() at registration
        // time (syscall 14, below) - sandbox them, same as any other
        // signature-verified spawn.
        bool sandboxed = (int) a1 != 0;
        int proc_index = spawn_process(start, end, load_vaddr, load_vaddr + 0x20000, sandboxed, NULL);
        if (proc_index < 0) {
            *result = (u64) -1;
            return true;
        }
        *result = (u64) g_processes[proc_index].task_index;
        return true;
    }
    if (num == 12) {
        int caller_process = g_tasks[g_current_task].process_index;
        if (caller_process >= 0) {
            u64 saved_flags = disable_interrupts();
            g_processes[caller_process].used = false;
            aio_process_exit(caller_process);  // before its pages go: nothing may copy into them after
            free_address_space(g_processes[caller_process].cr3);
            process_release_handles(caller_process);  // also frees its sandbox policies
            restore_interrupts(saved_flags);
        }
        // Same protection as the block above - used=false is shared
        // scheduler state yield()'s round-robin scan reads, so it needs
        // the identical disable_interrupts()/restore_interrupts() guard
        // even though it's outside the caller_process>=0 branch.
        u64 saved_flags2 = disable_interrupts();
        g_tasks[g_current_task].used = false;
        restore_interrupts(saved_flags2);
        yield();
        *result = 0;  // never actually reached - yield() never switches back to an exited task
        return true;
    }
    if (num == 14) {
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
            *result = (u64) -1;
            return true;
        }
        int caller_process = g_tasks[g_current_task].process_index;
        u8 caller_uid = caller_process < 0 ? 0 : g_processes[caller_process].uid;
        int n = vfs_read(path, &g_registered_service_buf[slot][0], REGISTERED_SERVICE_MAX_BYTES, caller_uid);
        if (n < 0) {
            *result = (u64) -1;
            return true;
        }
        // Faza I point 14, item 17: this is a real trust boundary (path
        // was read from writable storage) - verify once, here, at
        // registration time, so spawn_builtin (syscall 11, above) never
        // has to re-check on every later spawn. Overwrite the buffer
        // with just the verified payload (post-header), stripping the
        // signature header out before it's ever treated as executable
        // bytes.
        const u8* payload;
        u32 payload_len;
        const u8* manifest_text;
        u32 manifest_len;
        if (!exec_sign_verify(&g_registered_service_buf[slot][0], (u32) n, &payload, &payload_len,
                              &manifest_text, &manifest_len)) {
            *result = (u64) -1;
            return true;
        }
        // Registered services keep only their payload and are later run
        // under the default policy - a manifest would be silently dropped,
        // which could GRANT more than it declares. Refused instead.
        if (manifest_text != NULL) {
            *result = (u64) -1;
            return true;
        }
        u32 j = 0;
        while (j < payload_len) {
            g_registered_service_buf[slot][j] = payload[j];
            j = j + 1;
        }
        g_registered_service_used[slot] = true;
        g_registered_service_len[slot] = payload_len;
        *result = (u64) (slot + 1);  // index 0 stays reserved for the compile-time entry
        return true;
    }
    if (num == 15) {
        int index = (int) a1;
        int slot = index - 1;
        if (slot < 0 || slot >= REGISTERED_SERVICE_SLOTS) {
            *result = (u64) -1;
            return true;
        }
        if (!g_registered_service_used[slot]) {
            *result = (u64) -1;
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
        // syscall 3 already does, then the exact cooperative busy-yield
        // shape kernel/sched/task.c's own thread_join() already
        // established for threads (checking the process's own `used`
        // flag instead of the task's).
        int caller_process = g_tasks[g_current_task].process_index;
        if (caller_process < 0) {
            *result = (u64) -1;
            return true;
        }
        int handle_idx = (int) a1;
        if (handle_idx < 0 || handle_idx >= HANDLES_PER_PROCESS) {
            *result = (u64) -1;
            return true;
        }
        if (!g_handle_tables[caller_process][handle_idx].used) {
            *result = (u64) -1;
            return true;
        }
        if ((g_handle_tables[caller_process][handle_idx].rights & RIGHT_QUERY) == 0) {
            *result = (u64) -1;
            return true;
        }
        int obj_index = g_handle_tables[caller_process][handle_idx].object_index;
        if (g_objects[obj_index].type != OBJ_PROCESS) {
            *result = (u64) -1;
            return true;
        }
        int proc_idx = g_objects[obj_index].data_index;
        while (g_processes[proc_idx].used) {
            yield();
        }
        *result = 0;
        return true;
    }
    if (num == 49) {
        int caller_process = g_tasks[g_current_task].process_index;
        if (caller_process < 0) {
            *result = (u64) -1;
            return true;
        }
        g_processes[caller_process].uid = (u8) a1;
        *result = 0;
        return true;
    }
    // Per-process environment (Faza I point 3) - always the caller's own;
    // there is deliberately no way to read or write another process's env.
    if (num == 108) {
        // env_get(key, out_buf, out_len) -> value length, or -1
        int caller_process = g_tasks[g_current_task].process_index;
        *result = (u64) (i64) env_get(caller_process, (const char*) a1, (char*) a2, (u32) a3);
        return true;
    }
    if (num == 109) {
        // env_set(key, value) -> 0 / -1; value == 0 unsets key
        int caller_process = g_tasks[g_current_task].process_index;
        bool ok = env_set(caller_process, (const char*) a1, (const char*) a2);
        *result = ok ? 0 : (u64) -1;
        return true;
    }
    if (num == 110) {
        // env_entry(index, out_buf, out_len) -> "KEY=VALUE" length, or -1 past the end
        int caller_process = g_tasks[g_current_task].process_index;
        *result = (u64) (i64) env_entry(caller_process, (int) a1, (char*) a2, (u32) a3);
        return true;
    }
    return false;
}
