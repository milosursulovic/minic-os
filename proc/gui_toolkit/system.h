#pragma once
#include "core.h"
#include "channel.h"

// Ticks/time/date/term-scrollback/GUI-app-spawn wrappers - syscalls 35,
// 36, 40 (sys_info lives in vfs.h), 41. Split out of the former single
// gui_toolkit.h. time/date used to be syscalls 42/43 (direct kernel-side
// CMOS reads) - Faza I point 14 item 14 removed that path entirely and
// replaced it with real ring3 driver isolation (now the "time" service, services.h).

typedef struct __attribute__((packed)) {
    uint64_t since_pos;
    char* out_buf;
    uint32_t max_len;
} gt_term_read_args;

// Raw PIT ticks since boot (isr.c's g_tick_count) - uptime, not wall-clock
// time.
static __attribute__((unused)) uint64_t gt_get_ticks(void) {
    return gt_syscall(35, 0, 0, 0);
}

// Wall-clock time/date: gt_get_time()/gt_get_date() in services.h, served
// by the "time" service (the former single-client RTC driver, now any
// process's to call).

// Spawns one of the fixed compiled-in GUI apps (0=terminal, 1=file_manager,
// 2=settings - kernel/syscall/handlers/system.c's own gui_app_bounds())
// instead of kmain.c auto-spawning all of them at boot. Returns the new
// process's pid, or -1 on failure (unknown app id, or the process/task
// table is full).
static __attribute__((unused)) int gt_spawn_app(int app_id) {
    uint64_t result = gt_syscall(41, (uint64_t) app_id, 0, 0);
    if (result == (uint64_t) -1) {
        return -1;
    }
    return (int) result;
}

// True while the process with this pid (gt_spawn_app's result) is running.
static __attribute__((unused)) bool gt_process_alive(int pid) {
    return gt_syscall(145, (uint64_t) pid, 0, 0) == 1;
}

// Copies console-shell output produced since since_pos into out_buf (up
// to max_len bytes) - the same text every cmd_* already prints via
// vga_print/serial_print, mirrored kernel-side (kernel/drivers/io.c). Returns
// the number of bytes actually copied (0 if already caught up). If the
// caller fell more than TERM_SCROLLBACK_SIZE bytes behind, some output
// is silently lost - not resolved further than that (see syscall 36's
// comment in kernel/syscall/handlers/system.c).
static __attribute__((unused)) uint32_t gt_term_read(uint64_t since_pos, char* out_buf, uint32_t max_len) {
    gt_term_read_args args;
    args.since_pos = since_pos;
    args.out_buf = out_buf;
    args.max_len = max_len;
    return (uint32_t) gt_syscall(36, (uint64_t) &args, 0, 0);
}

// Network traffic since boot through either link (syscall 148).
#define GT_NET_RX_BYTES 0
#define GT_NET_TX_BYTES 1
#define GT_NET_RX_FRAMES 2
#define GT_NET_TX_FRAMES 3

static __attribute__((unused)) uint64_t gt_net_stat(int field) {
    return gt_syscall(148, (uint64_t) field, 0, 0);
}

// Shuts the machine down (ACPI S5) or reboots it - root only. Returns
// only if refused, or if shutdown isn't possible on this machine.
#define GT_POWER_OFF 0
#define GT_POWER_REBOOT 1

static __attribute__((unused)) bool gt_power(int action) {
    return gt_syscall(156, (uint64_t) action, 0, 0) == 0;
}
