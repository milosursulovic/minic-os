# Wraps the flattened editor.bin (the Makefile's APP_RULES template) -
# kernel/syscall/handlers/system.c's gui_app_bounds() (app_id 6) spawns
# it on demand from desktop_shell.c's MENU dropdown.
.intel_syntax noprefix

.global g_editor_prog_start
.global g_editor_prog_end

g_editor_prog_start:
.incbin "../../../build/proc/apps/editor/editor.bin"
g_editor_prog_end:
