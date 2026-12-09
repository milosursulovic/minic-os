// int 0x80 syscall gate. rax = number in, return value out; rdi/rsi/rdx
// = up to 3 args. Split across kernel/syscall/handlers/ - one file per
// subsystem, each documenting its own syscall numbers and argument
// conventions in its own top comment. This file is just the flat
// dispatch sequence: each handler returns true (with *result set) if it
// recognizes num, else false, so the next handler gets a turn.

#include "syscall.h"
#include "../sched/task.h"
#include "../../proc/process.h"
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

static uint64_t syscall_dispatch_locked(uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3) {
    // Faza I point 14, item 17: a sandboxed process (holding an
    // OBJ_SANDBOX handle - see kernel/security/sandbox/sandbox.h) is
    // refused before any handler even sees the call. Checked here, once,
    // at the real single choke point every syscall passes through.
    if (sandbox_denies(g_tasks[g_current_task].process_index, num)
        || sandbox_path_denied(g_tasks[g_current_task].process_index, num, a1)) {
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
    uint64_t result = syscall_dispatch_locked(num, a1, a2, a3);
    process_kill_if_faulted();  // the call faulted on one of its buffers
    bkl_exit(took);
    return result;
}
