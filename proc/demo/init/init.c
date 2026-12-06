// init - the first userspace process (Faza I point 11). Brings the
// system services up through the service manager, in dependency order
// (log first, so every later step can log), records each step in the
// system log, then stays resident.
//
// Supervision is the service manager's job, not init's: the kernel-side
// worker (kernel/services/service_manager.c) restarts any service that
// exits or crashes - a ring3 fault now kills just the faulting process
// (kernel/isr/isr.c), so a crashing service no longer takes the machine
// down with it.
//
// _start must be at offset 0 - same .text.start + ring3.ld requirement
// as every flat-loaded program.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../../gui_toolkit.h"

static void start_service(char* name, const char* started_line, const char* failed_line) {
    bool ok = gt_service_start(name);
    // The log service itself may be what just failed - then there is
    // nowhere to log to, and the serial echo below is all there is.
    if (gt_log(ok ? started_line : failed_line) < 0) {
        gt_debug_print(ok ? started_line : failed_line, 0);
    }
}

__attribute__((section(".text.start")))
void _start(void) {
    start_service("log", "init: started log", "init: FAILED to start log");
    start_service("time", "init: started time", "init: FAILED to start time");
    start_service("net", "init: started net", "init: FAILED to start net");
    gt_log("init: services up");
    for (;;) {
        gt_sleep_ticks(100000);  // stays resident without spinning
    }
}
