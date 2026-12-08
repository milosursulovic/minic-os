# Wraps the flattened archive.bin (the Makefile's APP_RULES template) -
# kernel/syscall/handlers/system.c's gui_app_bounds() (app_id 12) spawns
# it on demand from desktop_shell.c's MENU dropdown.
.intel_syntax noprefix

.global g_archive_prog_start
.global g_archive_prog_end

g_archive_prog_start:
.incbin "../../../build/proc/apps/archive/archive.bin"
g_archive_prog_end:
