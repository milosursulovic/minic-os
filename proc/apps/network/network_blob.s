# Wraps the flattened network.bin (the Makefile's APP_RULES template) -
# kernel/syscall/handlers/system.c's gui_app_bounds() (app_id 11) spawns
# it on demand from desktop_shell.c's MENU dropdown.
.intel_syntax noprefix

.global g_network_prog_start
.global g_network_prog_end

g_network_prog_start:
.incbin "../../../build/proc/apps/network/network.bin"
g_network_prog_end:
