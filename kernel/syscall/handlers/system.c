#include "system.h"
#include "../user_ptr.h"
#include "common.h"
#include "../../isr/isr.h"
#include "../../drivers/io/io.h"
#include "../../fs/minifs/minifs.h"
#include "../../mm/frames/frames.h"
#include "../../lib/rand.h"
#include "../../net/netdev/netdev.h"
#include "../../drivers/acpi/acpi.h"
#include "../../sched/task.h"
#include "../../fs/blockdev/blockdev.h"
#include "../../../proc/process.h"

// Main-thread stack of every compiled-in GUI app (see spawn_gui_app_index).

#pragma GCC visibility push(hidden)
extern uint8_t g_terminal_prog_start;
extern uint8_t g_terminal_prog_end;
extern uint8_t g_file_manager_prog_start;
extern uint8_t g_file_manager_prog_end;
extern uint8_t g_settings_prog_start;
extern uint8_t g_settings_prog_end;
extern uint8_t g_device_manager_prog_start;
extern uint8_t g_device_manager_prog_end;
extern uint8_t g_service_manager_prog_start;
extern uint8_t g_service_manager_prog_end;
extern uint8_t g_wifi_prog_start;
extern uint8_t g_editor_prog_start;
extern uint8_t g_editor_prog_end;
extern uint8_t g_calculator_prog_start;
extern uint8_t g_calculator_prog_end;
extern uint8_t g_taskmgr_prog_start;
extern uint8_t g_taskmgr_prog_end;
extern uint8_t g_sysmon_prog_start;
extern uint8_t g_sysmon_prog_end;
extern uint8_t g_image_viewer_prog_start;
extern uint8_t g_image_viewer_prog_end;
extern uint8_t g_network_prog_start;
extern uint8_t g_network_prog_end;
extern uint8_t g_archive_prog_start;
extern uint8_t g_archive_prog_end;
extern uint8_t g_browser_prog_start;
extern uint8_t g_browser_prog_end;
extern uint8_t g_media_player_prog_start;
extern uint8_t g_media_player_prog_end;
extern uint8_t g_software_prog_start;
extern uint8_t g_software_prog_end;
extern uint8_t g_wifi_prog_end;
#pragma GCC visibility pop

typedef struct __attribute__((packed)) {
    uint64_t since_pos;
    char* out_buf;
    uint32_t max_len;
} term_read_args;

typedef struct __attribute__((packed)) {
    uint32_t* total_frames_out;
    uint32_t* free_frames_out;
    uint32_t* disk_file_count_out;
} sys_info_args;

// Deliberately separate from handlers/process.c's builtin_program_bounds()
// - that one is the hello_service/register_service IPC demo registry,
// this one is the fixed set of compiled-in GUI apps desktop_shell.c's
// MENU dropdown can launch on demand instead of kmain.c auto-spawning
// all of them at boot.
static bool gui_app_bounds(int app_id, uint8_t** start_out, uint8_t** end_out) {
    if (app_id == 0) {
        *start_out = &g_terminal_prog_start;
        *end_out = &g_terminal_prog_end;
        return true;
    }
    if (app_id == 1) {
        *start_out = &g_file_manager_prog_start;
        *end_out = &g_file_manager_prog_end;
        return true;
    }
    if (app_id == 2) {
        *start_out = &g_settings_prog_start;
        *end_out = &g_settings_prog_end;
        return true;
    }
    if (app_id == 3) {
        *start_out = &g_device_manager_prog_start;
        *end_out = &g_device_manager_prog_end;
        return true;
    }
    if (app_id == 4) {
        *start_out = &g_service_manager_prog_start;
        *end_out = &g_service_manager_prog_end;
        return true;
    }
    if (app_id == 5) {
        *start_out = &g_wifi_prog_start;
        *end_out = &g_wifi_prog_end;
        return true;
    }
    if (app_id == 6) {
        *start_out = &g_editor_prog_start;
        *end_out = &g_editor_prog_end;
        return true;
    }
    if (app_id == 7) {
        *start_out = &g_calculator_prog_start;
        *end_out = &g_calculator_prog_end;
        return true;
    }
    if (app_id == 8) {
        *start_out = &g_taskmgr_prog_start;
        *end_out = &g_taskmgr_prog_end;
        return true;
    }
    if (app_id == 9) {
        *start_out = &g_sysmon_prog_start;
        *end_out = &g_sysmon_prog_end;
        return true;
    }
    if (app_id == 10) {
        *start_out = &g_image_viewer_prog_start;
        *end_out = &g_image_viewer_prog_end;
        return true;
    }
    if (app_id == 11) {
        *start_out = &g_network_prog_start;
        *end_out = &g_network_prog_end;
        return true;
    }
    if (app_id == 12) {
        *start_out = &g_archive_prog_start;
        *end_out = &g_archive_prog_end;
        return true;
    }
    if (app_id == 13) {
        *start_out = &g_software_prog_start;
        *end_out = &g_software_prog_end;
        return true;
    }
    if (app_id == 14) {
        *start_out = &g_media_player_prog_start;
        *end_out = &g_media_player_prog_end;
        return true;
    }
    if (app_id == 15) {
        *start_out = &g_browser_prog_start;
        *end_out = &g_browser_prog_end;
        return true;
    }
    return false;
}

// Real shared spawn path for a compiled-in GUI app by id - was inlined
// into syscall 41's own handler; pulled out so kernel/isr/isr.c's real
// Ctrl+Alt+T hotkey (Faza II point 17) can spawn the exact same way a
// ring3 caller's syscall does, with zero duplicated logic. Returns the
// new process index, or -1 (spawn_process's own convention) on failure.
int spawn_gui_app_index(int app_id) {
    uint8_t* start;
    uint8_t* end;
    if (!gui_app_bounds(app_id, &start, &end)) {
        return -1;
    }
    uint64_t load_vaddr = randomize_load_vaddr(BUILTIN_LOAD_BASE);
    const char* names = "terminal|files|settings|devices|services|wifi|editor|calculator|taskmgr|sysmon|viewer|network|archive|software|player|browser";
    char name[PROCESS_NAME_MAX];
    int field = 0;
    int n = 0;
    for (const char* c = names; *c != '\0'; c++) {
        if (*c == '|') {
            field++;
        } else if (field == app_id && n < PROCESS_NAME_MAX - 1) {
            name[n++] = *c;
        }
    }
    name[n] = '\0';
    // The growable main stack (kernel/mm/ustack/ustack.h): up to 8MB, and
    // nothing limits how big the image is.
    int index = spawn_process_with_stack(start, end, load_vaddr, SPAWN_STACK_GROWABLE, 0, false, NULL);
    process_set_name(index, name);
    return index;
}

bool syscall_system(uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t* result) {
    (void) a2;
    (void) a3;
    if (num == 35) {
        *result = g_tick_count;
        return true;
    }
    if (num == 36) {
        if (!user_ptr(a1)) {
            *result = 0;
            return true;
        }
        // Copied once: another thread can't swap the buffer after its check.
        term_read_args args_copy = *(term_read_args*) a1;
        term_read_args* args = &args_copy;
        if (!user_buf((uint64_t) args->out_buf, args->max_len)) {
            *result = 0;
            return true;
        }
        uint64_t since_pos = args->since_pos;
        // Caller fell behind further than the buffer holds - clamp to the
        // oldest byte still available. A caller that was already behind
        // before this clamp and tracks its own position as since_pos+copied
        // will re-sync from here; with a 16KB buffer and a caller that
        // polls every loop iteration, this is not expected to trigger in
        // practice - not resolved further than that.
        if (g_term_write_pos > TERM_SCROLLBACK_SIZE
            && since_pos < g_term_write_pos - TERM_SCROLLBACK_SIZE) {
            since_pos = g_term_write_pos - TERM_SCROLLBACK_SIZE;
        }
        uint32_t copied = 0;
        while (since_pos < g_term_write_pos && copied < args->max_len) {
            args->out_buf[copied] = g_term_scrollback[since_pos % TERM_SCROLLBACK_SIZE];
            since_pos = since_pos + 1;
            copied = copied + 1;
        }
        *result = (uint64_t) copied;
        return true;
    }
    if (num == 40) {
        if (!user_ptr(a1)) {
            *result = (uint64_t) -1;
            return true;
        }
        // Copied once: another thread can't swap a pointer after its check.
        sys_info_args args_copy = *(sys_info_args*) a1;
        sys_info_args* args = &args_copy;
        if (!user_ptr((uint64_t) args->total_frames_out) || !user_ptr((uint64_t) args->free_frames_out)
            || !user_ptr((uint64_t) args->disk_file_count_out)) {
            *result = (uint64_t) -1;
            return true;
        }
        *args->total_frames_out = g_ram_frames;
        *args->free_frames_out = g_free_frame_count;
        uint32_t file_count;
        fs_superblock_info(&file_count);
        *args->disk_file_count_out = file_count;
        *result = 0;
        return true;
    }
    if (num == 41) {
        // Returns the new process's pid (not its slot index, which gets
        // reused), or -1.
        int proc_index = spawn_gui_app_index((int) a1);
        *result = proc_index < 0 ? (uint64_t) -1 : (uint64_t) g_processes[proc_index].pid;
        return true;
    }
    if (num == 156) {
        // power(action): 0 = shut down (ACPI S5), 1 = reboot. Root only.
        // Returns -1 if refused or if shutdown isn't possible here.
        int proc = g_tasks[g_current_task].process_index;
        if (proc < 0 || g_processes[proc].uid != 0 || a1 > 1) {
            *result = (uint64_t) -1;
            return true;
        }
        blockdev_flush_dirty();  // nothing left in a disk's write cache
        if (a1 == 1) {
            power_reboot();
        }
        acpi_power_off();
        *result = (uint64_t) -1;  // still running: no usable S5
        return true;
    }
    if (num == 148) {
        // net_stats(field): 0 = bytes received, 1 = bytes sent, 2 =
        // frames received, 3 = frames sent - since boot, either link.
        if (a1 == 0) {
            *result = g_netdev_stats.rx_bytes;
        } else if (a1 == 1) {
            *result = g_netdev_stats.tx_bytes;
        } else if (a1 == 2) {
            *result = g_netdev_stats.rx_frames;
        } else if (a1 == 3) {
            *result = g_netdev_stats.tx_frames;
        } else {
            *result = (uint64_t) -1;
        }
        return true;
    }
    if (num == 145) {  // process_alive(pid) -> 1 while it runs, else 0
        *result = process_pid_alive((uint32_t) a1) ? 1 : 0;
        return true;
    }
    // Syscalls 42/43 (direct kernel-side rtc_read_time/rtc_read_date)
    // removed - Faza I point 14, item 14: real ring3 driver isolation.
    // There is now exactly one way for a ring3 process to get wall-clock
    // time, and it goes through the isolated driver (proc/drivers/
    // rtc_driver/rtc_driver.c) - no raw-port bypass for an arbitrary
    // process. The kernel's own internal need (kernel/lib/rand.c's ASLR
    // seed) still calls rtc_read_time() directly, unaffected by this.
    return false;
}
