// Process loader on top of per-process address spaces + the ring3 entry
// mechanism.

#include "process.h"
#include "../kernel/mm/frames/frames.h"
#include "../kernel/mm/paging/paging.h"
#include "../kernel/mm/ustack/ustack.h"
#include "../kernel/sched/task.h"
#include "ipc/object/object.h"
#include "../kernel/fs/vfs/vfs.h"
#include "../kernel/mm/heap/heap.h"
#include "../kernel/security/exec_sign/exec_sign.h"
#include "../kernel/security/sandbox/sandbox.h"
#include "ipc/socket/socket.h"
#include "ipc/port/port.h"
#include "ipc/aio/aio.h"
#include "../kernel/lib/strings.h"
#include "../kernel/drivers/io/io.h"
#include "../kernel/gfx/window/window.h"

#pragma GCC visibility push(hidden)
extern void run_ring3_test(uint64_t entry, uint64_t user_stack);
extern uint8_t g_test_prog_start;
extern uint8_t g_test_prog_end;
#pragma GCC visibility pop

process g_processes[MAX_PROCESSES];
int g_process_count;
static uint32_t g_next_pid = 1;

uint32_t process_next_pid(void) {
    uint32_t pid = g_next_pid;
    g_next_pid = g_next_pid + 1;
    return pid;
}

int process_index_of_pid(uint32_t pid) {
    int p = 0;
    while (p < g_process_count) {
        if (g_processes[p].used && g_processes[p].pid == pid) {
            return p;
        }
        p = p + 1;
    }
    return -1;
}

bool process_pid_alive(uint32_t pid) {
    return process_index_of_pid(pid) >= 0;
}

void process_set_name(int process_index, const char* name) {
    if (process_index < 0 || process_index >= MAX_PROCESSES) {
        return;
    }
    char* out = g_processes[process_index].name;
    int i = 0;
    while (i < PROCESS_NAME_MAX - 1 && name[i] != '\0') {
        out[i] = name[i];
        i = i + 1;
    }
    out[i] = '\0';
}

// Save/restore IF - same established pattern kernel/mm/frames/frames.c's
// alloc_frame()/kernel/mm/heap/heap.c's kalloc() use. Real stuck-respawn
// bug (found 2026-08-30, root-caused here): create_task_with_cr3() sets
// the new task's used=true immediately, making it schedulable, but
// spawn_process() below still has several steps left to finish wiring
// it up (ring3_entry_vaddr/stack, g_processes[proc_index], and the
// task's own process_index back-link). A timer-ISR preemption landing
// in that window could switch to the brand-new task while its
// process_index was still -1; for a program that exits almost
// instantly (hello_service.c is exactly process_exit() then an
// unreachable loop), the child's process_exit() syscall would then read
// process_index=-1, skip marking the process used=false, and just kill
// the task - orphaning the process record as used=true forever, since
// no task would ever call exit for that proc_index again. Disabling
// interrupts across the whole registration sequence closes the window.
static uint64_t disable_interrupts(void) {
    uint64_t saved_flags;
    __asm__ volatile("pushfq\n\tpop %0\n\tcli" : "=r"(saved_flags) : : "memory");
    return saved_flags;
}

static void restore_interrupts(uint64_t saved_flags) {
    __asm__ volatile("push %0\n\tpopfq" : : "r"(saved_flags) : "memory", "cc");
}

// run_ring3_test() never returns - last kernel-mode code this task runs.
void process_entry_trampoline(void) {
    task* self = &g_tasks[g_current_task];
    bkl_exit(true);  // reached via switch_context() under the lock; ring3 runs without it
    run_ring3_test(self->ring3_entry_vaddr, self->ring3_user_stack_top);
}

// Loads [image_start, image_end) into a fresh address space, maps a
// user stack, schedules a task entering ring3 at load_vaddr. Returns
// the process index, or -1 on failure. Reuses an exited process slot
// if one exists, else appends (bounded by 4).
int spawn_process(uint8_t* image_start, uint8_t* image_end, uint64_t load_vaddr, uint64_t stack_vaddr, bool sandboxed,
                  const app_manifest* manifest) {
    return spawn_process_with_stack(image_start, image_end, load_vaddr, stack_vaddr, 1, sandboxed, manifest);
}

int spawn_process_with_stack(uint8_t* image_start, uint8_t* image_end, uint64_t load_vaddr, uint64_t stack_vaddr,
                             uint32_t stack_pages, bool sandboxed, const app_manifest* manifest) {
    bool growable = stack_vaddr == SPAWN_STACK_GROWABLE;
    if (growable) {
        stack_vaddr = USTACK_MAIN_TOP_PAGE;
        stack_pages = 1;  // the rest of the reserve is mapped as it's touched
    }
    if (stack_pages == 0 || (uint64_t) (stack_pages - 1) * 4096 > stack_vaddr) {
        return -1;
    }
    // Both addresses can come straight from a process (syscall 6).
    uint64_t image_bytes = (uint64_t) image_end - (uint64_t) image_start;
    uint64_t stack_low = stack_vaddr - (uint64_t) (stack_pages - 1) * 4096;
    if (!user_pages_ok(load_vaddr, image_bytes) || !user_pages_ok(stack_low, (uint64_t) stack_pages * 4096)) {
        return -1;
    }
    int proc_index = -1;
    int p = 0;
    while (p < g_process_count) {
        if (!g_processes[p].used) {
            proc_index = p;
            break;
        }
        p = p + 1;
    }
    if (proc_index < 0 && g_process_count >= MAX_PROCESSES) {
        return -1;
    }

    // The image must end below its lowest stack page - mapping the stack
    // over the image's last pages would silently share them.
    if (load_vaddr < stack_vaddr + 4096 && stack_low < load_vaddr + ((image_bytes + 4095) & ~((uint64_t) 4095))) {
        return -1;
    }

    uint64_t cr3 = clone_address_space();
    if (cr3 == 0) {
        return -1;
    }

    uint64_t image_size = (uint64_t) image_end - (uint64_t) image_start;
    uint64_t page_count = (image_size + 4095) / 4096;
    uint64_t copied = 0;
    uint64_t page_index = 0;
    while (page_index < page_count) {
        void* frame = alloc_frame();
        if (frame == NULL) {
            return -1;
        }
        if (!map_page_in(cr3, load_vaddr + (page_index * 4096), (uint64_t) frame, 0x06)) {  // writable + user
            free_frame(frame);
            return -1;
        }
        // frame's address is identity-mapped, so write straight through it.
        uint8_t* dst = (uint8_t*) frame;
        uint32_t i = 0;
        while (i < 4096 && copied < image_size) {
            dst[i] = image_start[copied];
            copied = copied + 1;
            i = i + 1;
        }
        page_index = page_index + 1;
    }

    // NX on the stack only - the image itself has no code/data split to mark NX.
    for (uint32_t s = 0; s < stack_pages; s++) {
        if (!ustack_map_top(cr3, stack_low + (uint64_t) s * 4096)) {
            return -1;
        }
    }

    // Critical section: from the moment the task exists (and is therefore
    // schedulable - see this file's own disable_interrupts() comment
    // above) until it's fully wired up. Without this, a timer-ISR
    // preemption in the middle could run the brand-new task before its
    // process_index back-link is set.
    uint64_t saved_flags = disable_interrupts();

    int task_index = create_task_with_cr3(&process_entry_trampoline, cr3);
    if (task_index < 0) {
        restore_interrupts(saved_flags);
        return -1;
    }
    g_tasks[task_index].ring3_entry_vaddr = load_vaddr;
    g_tasks[task_index].ring3_user_stack_top = stack_vaddr + 4096;

    if (proc_index < 0) {
        proc_index = g_process_count;
        g_process_count = g_process_count + 1;
    }
    g_processes[proc_index].used = true;
    g_processes[proc_index].pid = process_next_pid();
    g_processes[proc_index].name[0] = '\0';
    g_processes[proc_index].critical = false;
    g_processes[proc_index].cr3 = cr3;
    g_processes[proc_index].task_index = task_index;
    g_processes[proc_index].uid = 0;
    g_processes[proc_index].main_stack_vaddr = stack_vaddr;
    g_processes[proc_index].ustack_main = growable;
    g_processes[proc_index].ustack_thread_slots = 0;
    // Still the spawning task here: a process calling spawn (syscalls
    // 11/15) passes its environment on; a kernel-side spawn gets none.
    env_inherit(proc_index, g_tasks[g_current_task].process_index);
    mem_regions_reset(proc_index);  // fresh address space: no regions
    g_tasks[task_index].process_index = proc_index;
    g_tasks[task_index].affinity = TASK_AFFINITY_ALL;  // a new program may run on any CPU

    // handle 0 = myself, free for every process. (A reused slot's handle
    // table is already clean - process_exit() clears it at exit time.)
    int self_object = alloc_object(OBJ_PROCESS, proc_index);
    alloc_handle(proc_index, self_object, RIGHT_QUERY);

    // Faza I point 14, item 17: granted here, inside the same protected
    // section as the self-handle above, not after this function returns -
    // otherwise the brand-new task (already schedulable the instant
    // create_task_with_cr3() ran) could get preempted into and make a
    // syscall before the restriction actually existed. Fail closed: a
    // program whose sandbox can't be fully granted (out of policy/object/
    // handle slots) never runs - it used to run unrestricted.
    bool sandbox_ok = true;
    if (sandboxed) {
        int policy_slot = manifest != NULL
            ? sandbox_policy_from_manifest(manifest)
            : sandbox_policy_create(sandbox_default_denied_low(), sandbox_default_denied_high());
        sandbox_ok = policy_slot >= 0 && sandbox_grant(proc_index, policy_slot);
        if (policy_slot >= 0 && !sandbox_ok) {
            sandbox_policy_free(policy_slot);
        }
    }
    if (sandbox_ok) {
        sandbox_ok = sandbox_inherit(proc_index, g_tasks[g_current_task].process_index);
    }
    if (!sandbox_ok) {
        process_release_handles(proc_index);
        g_processes[proc_index].used = false;
        g_tasks[task_index].used = false;
        restore_interrupts(saved_flags);
        free_address_space(cr3);  // never ran: nothing else references it
        return -1;
    }

    restore_interrupts(saved_flags);
    return proc_index;
}

// Faza I point 14, item 17: this is a real trust boundary - path can
// point anywhere writable (/system, /apps, /fat32), so unlike every
// direct spawn_process() call site above (all trusted builtins baked
// into kernel.elf at link time), whatever this reads must carry a valid
// kernel/security/exec_sign/ signature before a single byte of it runs.
// A verified spawn is also automatically sandboxed (sandboxed=true) -
// least-privilege by default for anything loaded from disk, no opt-out.
static int spawn_verified_image(const char* path, const uint8_t* image, uint32_t n, uint64_t load_vaddr,
                                uint64_t stack_vaddr, uint32_t stack_pages) {
    // Named after the file: "/system/testprog.bin" -> "testprog.bin".
    const char* base = path;
    for (const char* c = path; *c != '\0'; c++) {
        if (*c == '/') {
            base = c + 1;
        }
    }
    const uint8_t* payload;
    uint32_t payload_len;
    const uint8_t* manifest_text;
    uint32_t manifest_len;
    if (!exec_sign_verify(image, n, &payload, &payload_len, &manifest_text, &manifest_len)) {
        return -1;
    }
    // Faza I point 14: a signed manifest replaces the default policy with
    // exactly what it declares. An invalid one refuses the program.
    if (manifest_text != NULL) {
        app_manifest manifest;
        if (!manifest_parse(manifest_text, manifest_len, &manifest)) {
            return -1;
        }
        int index = spawn_process_with_stack((uint8_t*) payload, (uint8_t*) payload + payload_len, load_vaddr,
                                             stack_vaddr, stack_pages, true, &manifest);
        process_set_name(index, base);
        return index;
    }
    int index = spawn_process_with_stack((uint8_t*) payload, (uint8_t*) payload + payload_len, load_vaddr, stack_vaddr,
                                         stack_pages, true, NULL);
    process_set_name(index, base);
    return index;
}

int spawn_process_from_path(const char* path, uint64_t load_vaddr, uint64_t stack_vaddr, uint32_t stack_pages) {
    uint32_t n;
    uint8_t* image = vfs_read_whole(path, PROCESS_IMAGE_MAX, &n, 0);  // fully-permissive spawn read, as before
    if (image == NULL) {
        return -1;
    }
    // spawn_process_with_stack() copies the payload into the new address
    // space, so the buffer is only needed until then.
    int index = spawn_verified_image(path, image, n, load_vaddr, stack_vaddr, stack_pages);
    kfree(image);
    return index;
}

void process_kill_if_faulted(void) {
    int process_index = g_tasks[g_current_task].process_index;
    if (!g_tasks[g_current_task].fault_kill || process_index < 0 || !g_processes[process_index].used) {
        return;
    }
    serial_print("process 0x");
    serial_print_hex((uint64_t) process_index);
    serial_print(" killed: a syscall faulted on its buffer\n");
    process_terminate(process_index);
    yield();  // never returns: this task is no longer schedulable
}

void process_terminate(int process_index) {
    if (process_index < 0 || process_index >= MAX_PROCESSES) {
        return;
    }
    uint64_t saved_flags = disable_interrupts();
    if (!g_processes[process_index].used) {
        restore_interrupts(saved_flags);
        return;
    }
    g_processes[process_index].used = false;
    aio_process_exit(process_index);   // before its pages go: nothing may copy into them after
    port_process_exit(process_index);  // fail its callers, drop calls it was making
    // Every thread, not just the caller. Real bug fixed 2026-12-06:
    // process exit used to stop only the calling task, so any other
    // thread of the same process kept running on an address space that
    // had just been freed.
    int t = 0;
    while (t < g_task_count) {
        if (g_tasks[t].used && g_tasks[t].process_index == process_index) {
            g_tasks[t].used = false;
        }
        t = t + 1;
    }
    // Its threads may be running on other CPUs right now: get every CPU
    // off this address space before its frames go back to the allocator.
    smp_evict_address_space(g_processes[process_index].cr3);
    // ...including this one: a process exiting (or faulting) tears itself
    // down while still on its own CR3. Real bug found with SMP: yield()
    // briefly hands the big kernel lock to another CPU, which could get
    // this very PML4 frame back from alloc_frame() and overwrite it while
    // this CPU was still translating through it.
    uint64_t current_cr3;
    __asm__ volatile("mov %%cr3, %0" : "=r"(current_cr3));
    if (current_cr3 == g_processes[process_index].cr3) {
        load_cr3(g_pml4_phys);
    }
    free_address_space(g_processes[process_index].cr3);
    process_release_handles(process_index);  // also frees its sandbox policies
    // Its windows go with it - left behind, a dead app's window stays on
    // screen forever and its slot can't be reused.
    if (window_close_owned(process_index)) {
        compositor_redraw();
    }
    restore_interrupts(saved_flags);
}

void process_release_handles(int process_index) {
    int h = 0;
    while (h < HANDLES_PER_PROCESS) {
        handle* hd = &g_handle_tables[process_index][h];
        // Only an object no other process holds a handle to goes with this
        // one (a granted socket, shared memory, ... outlives its creator).
        if (hd->used && handle_close(process_index, h)) {
            if (g_objects[hd->object_index].type == OBJ_SANDBOX) {
                sandbox_policy_free(g_objects[hd->object_index].data_index);
            }
            if (g_objects[hd->object_index].type == OBJ_PORT && (hd->rights & RIGHT_RECEIVE) != 0) {
                int slot = port_resolve(g_objects[hd->object_index].data_index);
                if (slot >= 0 && g_ports[slot].owner_process == process_index) {
                    port_destroy(g_objects[hd->object_index].data_index);
                }
            }
            if (g_objects[hd->object_index].type == OBJ_SOCKET) {
                // No FIN exchange: process exit runs with interrupts off.
                socket_abort(g_objects[hd->object_index].data_index);
            }
            free_object(hd->object_index);
        }
        h = h + 1;
    }
}

// --- Per-process environment (Faza I point 3) ---

// Bounded copy; false if src (including its NUL) doesn't fit in max.
static bool env_copy_str(char* dst, const char* src, uint32_t max) {
    uint32_t i = 0;
    while (i < max) {
        dst[i] = src[i];
        if (src[i] == '\0') {
            return true;
        }
        i = i + 1;
    }
    return false;
}

static bool env_valid_process(int process_index) {
    return process_index >= 0 && process_index < MAX_PROCESSES && g_processes[process_index].used;
}

void env_inherit(int child_process, int parent_process) {
    env_var* child = &g_processes[child_process].env[0];
    bool has_parent = parent_process >= 0 && parent_process < MAX_PROCESSES
        && parent_process != child_process && g_processes[parent_process].used;
    int i = 0;
    while (i < ENV_MAX_VARS) {
        if (has_parent) {
            child[i] = g_processes[parent_process].env[i];
        } else {
            child[i].used = false;
        }
        i = i + 1;
    }
}

static int env_find(int process_index, const char* key) {
    int i = 0;
    while (i < ENV_MAX_VARS) {
        env_var* v = &g_processes[process_index].env[i];
        if (v->used && streq(v->key, key)) {
            return i;
        }
        i = i + 1;
    }
    return -1;
}

int env_get(int process_index, const char* key, char* out, uint32_t out_len) {
    if (!env_valid_process(process_index)) {
        return -1;
    }
    int slot = env_find(process_index, key);
    if (slot < 0 || !env_copy_str(out, g_processes[process_index].env[slot].value, out_len)) {
        return -1;
    }
    return strlen_(out);
}

bool env_set(int process_index, const char* key, const char* value) {
    if (!env_valid_process(process_index)) {
        return false;
    }
    char key_buf[ENV_KEY_MAX];
    if (!env_copy_str(key_buf, key, ENV_KEY_MAX) || key_buf[0] == '\0') {
        return false;
    }
    int i = 0;
    while (key_buf[i] != '\0') {
        if (key_buf[i] == '=') {
            return false;
        }
        i = i + 1;
    }
    int slot = env_find(process_index, key_buf);
    if (value == NULL) {
        if (slot >= 0) {
            g_processes[process_index].env[slot].used = false;
        }
        return true;
    }
    char value_buf[ENV_VALUE_MAX];
    if (!env_copy_str(value_buf, value, ENV_VALUE_MAX)) {
        return false;
    }
    if (slot < 0) {
        int free_slot = 0;
        while (free_slot < ENV_MAX_VARS && g_processes[process_index].env[free_slot].used) {
            free_slot = free_slot + 1;
        }
        if (free_slot == ENV_MAX_VARS) {
            return false;
        }
        slot = free_slot;
    }
    env_var* v = &g_processes[process_index].env[slot];
    env_copy_str(v->key, key_buf, ENV_KEY_MAX);
    env_copy_str(v->value, value_buf, ENV_VALUE_MAX);
    v->used = true;
    return true;
}

int env_entry(int process_index, int index, char* out, uint32_t out_len) {
    if (!env_valid_process(process_index) || index < 0) {
        return -1;
    }
    int seen = 0;
    int i = 0;
    while (i < ENV_MAX_VARS) {
        env_var* v = &g_processes[process_index].env[i];
        if (v->used) {
            if (seen == index) {
                int key_len = strlen_(v->key);
                int value_len = strlen_(v->value);
                if ((uint32_t) (key_len + 1 + value_len + 1) > out_len) {
                    return -1;
                }
                env_copy_str(out, v->key, ENV_KEY_MAX);
                out[key_len] = '=';
                env_copy_str(&out[key_len + 1], v->value, ENV_VALUE_MAX);
                return key_len + 1 + value_len;
            }
            seen = seen + 1;
        }
        i = i + 1;
    }
    return -1;
}
