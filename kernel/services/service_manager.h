#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

// A real, named, generic Service Manager - "service start/stop/restart/
// status <name>", the roadmap's own literal text. proc/demo/init/init.c
// already proves the underlying crash-restart mechanism end-to-end
// (spawn, poll for real exit, respawn) but hardcoded to one service and
// ring3-side (it goes through syscalls only because ring3 code has no
// other way to see process state) - this lives in the kernel instead,
// where checking a real exit is just `!g_processes[i].used`, the exact
// flag process_exit() itself clears.
//
// stop/kill really end the process (proc/process.h's process_terminate):
// stop also disables auto-restart; kill leaves it on, which is exactly a
// crash from the service manager's point of view - the worker below
// brings it back.
#define SERVICE_SLOTS 8

typedef struct {
    bool used;
    char name[32];
    uint8_t* image_start;
    uint8_t* image_end;
    bool auto_restart;
    bool running;
    int process_index;   // valid only while running
    uint32_t restart_count;   // real, observable - bumped only on a genuine respawn
    uint16_t io_port_lo;      // nonzero: granted [lo, hi] as handle 1 on every (re)spawn
    uint16_t io_port_hi;
} service_entry;

extern service_entry g_services[SERVICE_SLOTS];

// Adds a named definition, not yet running - matches real service
// managers (registered != started).
int service_register(const char* name, uint8_t* image_start, uint8_t* image_end, bool auto_restart);
// A service that drives a device directly (the time service owns the
// CMOS RTC ports) gets that port range as handle 1 every time it runs.
bool service_set_io_ports(const char* name, uint16_t lo, uint16_t hi);
bool service_start(const char* name);
// Terminates the running process but keeps auto-restart - a real crash
// as far as the restart logic can tell.
bool service_kill(const char* name);
// True if process_index is a currently running service - only those may
// create named ports (proc/ipc/port/port.h).
bool service_owns_process(int process_index);
// Terminates it and disables auto-restart.
bool service_stop(const char* name);
bool service_restart(const char* name);
bool service_get_status(const char* name, bool* running_out, uint32_t* restart_count_out, int* process_index_out);

// By-index enumeration (mirrors kernel/drivers/device_manager/device_manager.h's
// device_manager_get shape) - service_get_status/find_service are name-based
// only, nothing before this could list "every registered service" for a
// GUI to render as rows. flags_out packs used(bit0)/running(bit1)/
// auto_restart(bit2), same multi-value packing style syscall 42 sys_time
// already uses. Returns false for an out-of-range or unused slot.
bool service_list_entry(int index, char* name_out, uint32_t* flags_out, uint32_t* restart_count_out);

// Background kernel task (kmain.c, same shape as io_worker_entry/etc) -
// loops forever, respawning any used&&running&&auto_restart service
// whose process has genuinely exited.
void service_manager_worker_entry(void);

#pragma GCC visibility pop
