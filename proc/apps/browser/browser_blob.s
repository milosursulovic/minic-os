# Wraps the flattened browser.bin (the Makefile's APP_RULES template) -
# kernel/syscall/handlers/system.c's gui_app_bounds() (app_id 15) spawns
# it on demand from desktop_shell.c's MENU dropdown.
.intel_syntax noprefix

.global g_browser_prog_start
.global g_browser_prog_end

g_browser_prog_start:
.incbin "../../../build/proc/apps/browser/browser.bin"
g_browser_prog_end:
