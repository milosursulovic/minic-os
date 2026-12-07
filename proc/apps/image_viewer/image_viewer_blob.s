# Wraps the flattened image_viewer.bin (the Makefile's APP_RULES template) -
# kernel/syscall/handlers/system.c's gui_app_bounds() (app_id 10) spawns
# it on demand from desktop_shell.c's MENU dropdown.
.intel_syntax noprefix

.global g_image_viewer_prog_start
.global g_image_viewer_prog_end

g_image_viewer_prog_start:
.incbin "../../../build/proc/apps/image_viewer/image_viewer.bin"
g_image_viewer_prog_end:
