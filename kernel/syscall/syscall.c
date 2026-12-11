// int 0x80 syscall gate. rax = number in, return value out; rdi/rsi/rdx
// = up to 3 args. Split across kernel/syscall/handlers/ - one file per
// subsystem, each documenting its own syscall numbers and argument
// conventions in its own top comment. This file is just the flat
// dispatch sequence: each handler returns true (with *result set) if it
// recognizes num, else false, so the next handler gets a turn.

#include "syscall.h"
#include "../sched/task.h"
#include "../../proc/process.h"
#include "user_ptr.h"
#include "syslat.h"
#include "../security/sandbox/sandbox.h"
#include "handlers/core.h"
#include "handlers/process.h"
#include "handlers/vfs.h"
#include "handlers/channel.h"
#include "handlers/io_request.h"
#include "handlers/net_request.h"
#include "handlers/window.h"
#include "handlers/system.h"
#include "handlers/file.h"
#include "handlers/pipe.h"
#include "handlers/shm.h"
#include "handlers/socket.h"
#include "handlers/device.h"
#include "handlers/service_manager.h"
#include "handlers/thread.h"
#include "handlers/sync.h"
#include "handlers/directory.h"
#include "handlers/users.h"
#include "handlers/fork.h"
#include "handlers/port_io.h"
#include "handlers/wifi.h"
#include "handlers/memory.h"
#include "handlers/aio.h"
#include "handlers/service_port.h"
#include "handlers/audio.h"
#include "handlers/pkg.h"
#include "handlers/random.h"

int syscall_path_kind(uint64_t num) {
    switch (num) {
        case 4: case 5:         // vfs_read / vfs_write
        case 6: case 14:        // spawn / register_service from a path
        case 16: case 18:       // async io_request read / write
        case 44:                // file_open
        case 87:                // directory_open
        case 98:                // unlink
        case 158: case 159:     // vfs_mkdir / vfs_writable
            return SYSCALL_PATH_A1;
        case 37:                // directory listing (fs_list_args)
        case 97:                // stat (vfs_stat_args)
            return SYSCALL_PATH_A1_STRUCT;
        case 38: case 39:       // MiniFS delete / mkdir
        case 50: case 51:       // MiniFS set owner / mode
            return SYSCALL_PATH_MINIFS;
        default:
            return SYSCALL_PATH_NONE;
    }
}

const char* syscall_path(void) {
    return g_tasks[g_current_task].syscall_path;
}

// Copies this syscall's path into task.syscall_path; false if it isn't a
// user-space string or is too long. Read once, here - the struct's path
// field included.
static bool copy_syscall_path(int kind, uint64_t a1) {
    if (!user_ptr(a1)) {
        return false;
    }
    uint64_t src = kind == SYSCALL_PATH_A1_STRUCT ? *(const uint64_t*) a1 : a1;
    if (!user_ptr(src)) {
        return false;
    }
    const char* in = (const char*) src;
    char* out = g_tasks[g_current_task].syscall_path;
    for (int i = 0; i < SYSCALL_PATH_MAX; i++) {
        out[i] = in[i];
        if (out[i] == '\0') {
            return true;
        }
    }
    return false;
}

static uint64_t syscall_dispatch_locked(uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3) {
    int process_index = g_tasks[g_current_task].process_index;
    int path_kind = syscall_path_kind(num);
    if (path_kind != SYSCALL_PATH_NONE && !copy_syscall_path(path_kind, a1)) {
        // These four report success as a bool: false, not -1.
        return num == 37 || num == 38 || num == 39 || num == 159 ? 0 : (uint64_t) -1;
    }
    // Faza I point 14, item 17: a sandboxed process (holding an
    // OBJ_SANDBOX handle - see kernel/security/sandbox/sandbox.h) is
    // refused before any handler even sees the call. Checked here, once,
    // at the real single choke point every syscall passes through.
    if (sandbox_denies(process_index, num)
        || (path_kind != SYSCALL_PATH_NONE && sandbox_path_denied(process_index, path_kind, syscall_path()))) {
        return (uint64_t) -1;
    }
    uint64_t result;
    if (syscall_core(num, a1, a2, a3, &result)) return result;
    if (syscall_process(num, a1, a2, a3, &result)) return result;
    if (syscall_vfs(num, a1, a2, a3, &result)) return result;
    if (syscall_channel(num, a1, a2, a3, &result)) return result;
    if (syscall_io_request(num, a1, a2, a3, &result)) return result;
    if (syscall_net_request(num, a1, a2, a3, &result)) return result;
    if (syscall_window(num, a1, a2, a3, &result)) return result;
    if (syscall_system(num, a1, a2, a3, &result)) return result;
    if (syscall_file(num, a1, a2, a3, &result)) return result;
    if (syscall_pipe(num, a1, a2, a3, &result)) return result;
    if (syscall_shm(num, a1, a2, a3, &result)) return result;
    if (syscall_socket(num, a1, a2, a3, &result)) return result;
    if (syscall_device(num, a1, a2, a3, &result)) return result;
    if (syscall_service_manager(num, a1, a2, a3, &result)) return result;
    if (syscall_thread(num, a1, a2, a3, &result)) return result;
    if (syscall_sync(num, a1, a2, a3, &result)) return result;
    if (syscall_directory(num, a1, a2, a3, &result)) return result;
    if (syscall_users(num, a1, a2, a3, &result)) return result;
    if (syscall_fork(num, a1, a2, a3, &result)) return result;
    if (syscall_port_io(num, a1, a2, a3, &result)) return result;
    if (syscall_wifi(num, a1, a2, a3, &result)) return result;
    if (syscall_memory(num, a1, a2, a3, &result)) return result;
    if (syscall_aio(num, a1, a2, a3, &result)) return result;
    if (syscall_service_port(num, a1, a2, a3, &result)) return result;
    if (syscall_audio(num, a1, a2, a3, &result)) return result;
    if (syscall_pkg(num, a1, a2, a3, &result)) return result;
    if (syscall_random(num, a1, a2, a3, &result)) return result;
    return (uint64_t) -1;  // unknown syscall
}

// The int 0x80 entry (boot/interrupts.s): every syscall runs under the
// big kernel lock (kernel/smp/smp.h).
uint64_t syscall_dispatch(uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3) {
    bool took = bkl_enter();
    task* self = &g_tasks[g_current_task];
    syslat_enter(self, num);
    uint64_t result = syscall_dispatch_locked(num, a1, a2, a3);
    process_kill_if_faulted();  // the call faulted on one of its buffers
    syslat_leave(self);
    bkl_exit(took);
    return result;
}
