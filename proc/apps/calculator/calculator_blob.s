# Wraps the flattened calculator.bin (the Makefile's APP_RULES template) -
# kernel/syscall/handlers/system.c's gui_app_bounds() (app_id 7) spawns
# it on demand from desktop_shell.c's MENU dropdown.
.intel_syntax noprefix

.global g_calculator_prog_start
.global g_calculator_prog_end

g_calculator_prog_start:
.incbin "../../../build/proc/apps/calculator/calculator.bin"
g_calculator_prog_end:
