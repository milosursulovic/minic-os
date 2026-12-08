# Wraps the flattened software.bin (the Makefile's APP_RULES template) -
# kernel/syscall/handlers/system.c's gui_app_bounds() (app_id 13) spawns
# it on demand from desktop_shell.c's MENU dropdown.
.intel_syntax noprefix

.global g_software_prog_start
.global g_software_prog_end

g_software_prog_start:
.incbin "../../../build/proc/apps/software/software.bin"
g_software_prog_end:
